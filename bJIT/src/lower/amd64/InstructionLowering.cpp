#include "lower/amd64/InstructionLowering.hpp"

#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "translate/amd64/WriteMarks.hpp"

#include <array>
#include <bit>
#include <cstring>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;
        using bil::Opcode;
        using bil::Operation;
        using bil::Type;
        namespace slots = lift::slots;

        constexpr x86::Gp s_Context = x86::r15;
        // What values are computed in. R8 saves what an operation borrows: RAX for CMPXCHG, RCX
        // for counts, and is the second page in write marks.
        constexpr x86::Gp s_A = x86::r14;
        constexpr x86::Gp s_B = x86::r13;
        constexpr x86::Gp s_C = x86::r11;
        constexpr x86::Gp s_Saved = x86::r8;
        constexpr x86::Vec s_Vector = x86::xmm8;

        // FXSAVE's layout: the control and status words, the abridged tag byte, MXCSR, the
        // x87 registers from ST(0), 16 bytes apart, and the XMM registers.
        constexpr std::uint32_t ImageControl = 0;
        constexpr std::uint32_t ImageStatus = 2;
        constexpr std::uint32_t ImageTags = 4;
        constexpr std::uint32_t ImageMXCSR = 24;
        constexpr std::uint32_t ImageRegisters = 32;
        constexpr std::uint32_t ImageXMM = 160;
        // TOP's bits in the status word.
        constexpr std::uint32_t TopShift = 11;
        constexpr std::uint32_t TopMask = 0x3800;

        x86::Mem field(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(s_Context, static_cast<std::int32_t>(offset), size);
        }

        x86::Mem cell(std::uint32_t value, std::uint32_t size = 8)
        {
            return field(offsetof(ThreadContext, LoweredValue) + std::size_t{ value } * 16, size);
        }

        // The high half of a value's cell: an f80's sign and exponent.
        x86::Mem cellHigh(std::uint32_t value, std::uint32_t size = 8)
        {
            return field(offsetof(ThreadContext, LoweredValue) + std::size_t{ value } * 16 + 8, size);
        }

        x86::Mem image(std::uint32_t offset, std::uint32_t size)
        {
            return field(offsetof(ThreadContext, FloatImage) + offset, size);
        }

        // The image's register or XMM entry whose index times 16 is in index.
        x86::Mem imageEntry(x86::Gp index, std::uint32_t at, std::uint32_t size)
        {
            return x86::ptr(s_Context, index.r64(), 0, static_cast<std::int32_t>(offsetof(ThreadContext, FloatImage) + at), size);
        }

        // Runs one operation by its interpreter handler, over the context's values: what the helper
        // stub calls, for operations with no code of their own. A handler that stops the thread
        // leaves why in the context.
        void runOperation(ThreadContext* context, const bil::Instruction* instruction)
        {
            bil::BlockExit exit;
            bil::Frame frame{ .Values = reinterpret_cast<bil::Cell*>(context->LoweredValue), .State = reinterpret_cast<std::byte*>(context), .Exit = &exit, .Current = instruction, .Journal = nullptr };
            if (instruction->Run(instruction, frame) == nullptr)
            {
                context->Stop = exit.Reason;
                context->Fault = exit.Fault;
                context->EIP = exit.Source;
            }
        }

        bool isFlag(std::uint32_t slot)
        {
            return slot >= slots::CF && slot <= slots::OF;
        }

        // The x87, MMX, SSE and MXCSR state: all from FPUTop on.
        bool isFloating(std::uint32_t slot)
        {
            return slot >= slots::FPUTop;
        }

        // The first slot of the array a floating register's slot is in.
        std::uint32_t arrayOf(std::uint32_t slot)
        {
            if (slot >= slots::MM)
            {
                return slots::MM;
            }
            if (slot >= slots::XMM)
            {
                return slots::XMM;
            }
            return slots::FPR;
        }

        // A slot's bit in the word its home is a byte of, from home's offset in it.
        std::uint32_t bitOf(std::uint32_t slot, std::size_t word)
        {
            const bil::SlotHome home = lift::guestLayout().slot(slot).Home;
            return static_cast<std::uint32_t>((home.Offset - word) * 8 + home.Bit);
        }

        class InstructionLowerer
        {
        public:
            InstructionLowerer(Translation& translation, const bil::Block& block, const bil::PreparedBlock& prepared, Address next, bool continues) :
                m_Translation(translation),
                m_Assembler(translation.assembler()),
                m_Block(block),
                m_Prepared(prepared),
                m_Next(next),
                m_Continues(continues),
                m_Based(translation.based())
            {
                for (const Operation& operation : block.Operations)
                {
                    const bool state = operation.Code == Opcode::GetState || operation.Code == Opcode::SetState || operation.Code == Opcode::GetStateAt || operation.Code == Opcode::SetStateAt;
                    const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                    m_Floating = m_Floating || (state && isFloating(slot));
                    const bool array = slot >= slots::FPR && slot < slots::FPUTags;
                    const bool registers = state && slot != slots::XMM && (array ? arrayOf(slot) != slots::XMM : slot == slots::FPUTop && operation.Code == Opcode::SetState);
                    m_Registers = m_Registers || registers;
                }
            }

            Outcome lower()
            {
                x86::Assembler& a = m_Assembler;
                a.pushfq();
                a.pop(field(offsetof(ThreadContext, FlagsImage), 8));
                if (m_Floating)
                {
                    a.fxsave64(x86::ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, FloatImage))));
                    // Control 0x37F: what converting the registers rounds to nearest with.
                    a.fninit();
                }
                if (m_Registers)
                {
                    moveRegisters(true);
                }
                for (std::uint32_t index = 0; index < m_Block.Operations.size(); index++)
                {
                    const Operation& operation = m_Block.Operations[index];
                    if (bil::info(operation.Code).Terminator)
                    {
                        return terminate(operation);
                    }
                    const Emit emit = emitTable()[static_cast<std::size_t>(operation.Code)];
                    if (emit != nullptr)
                    {
                        (this->*emit)(index, operation);
                    }
                    else
                    {
                        helper(index, operation);
                    }
                }
                // A verified block ends with a terminator.
                restore();
                return Outcome::Continue;
            }

        private:
            using Emit = void (InstructionLowerer::*)(std::uint32_t, const Operation&);
            using EmitTable = std::array<Emit, bil::OpcodeCount>;

            static const EmitTable& emitTable()
            {
                static const EmitTable s_Table = []
                {
                    EmitTable table{};
                    const auto set = [&](Opcode code, Emit emit)
                    {
                        table[static_cast<std::size_t>(code)] = emit;
                    };
                    set(Opcode::Const, &InstructionLowerer::constant);
                    set(Opcode::GetState, &InstructionLowerer::getState);
                    set(Opcode::SetState, &InstructionLowerer::setState);
                    set(Opcode::GetStateAt, &InstructionLowerer::getStateAt);
                    set(Opcode::SetStateAt, &InstructionLowerer::setStateAt);
                    set(Opcode::Extract, &InstructionLowerer::extract);
                    set(Opcode::Insert, &InstructionLowerer::insert);
                    for (const Opcode code : { Opcode::Add, Opcode::Sub, Opcode::Mul, Opcode::And, Opcode::Or, Opcode::Xor })
                    {
                        set(code, &InstructionLowerer::binary);
                    }
                    for (const Opcode code : { Opcode::ShiftLeft, Opcode::ShiftRight, Opcode::ShiftRightArithmetic, Opcode::RotateLeft, Opcode::RotateRight })
                    {
                        set(code, &InstructionLowerer::shift);
                    }
                    set(Opcode::Neg, &InstructionLowerer::unary);
                    set(Opcode::Not, &InstructionLowerer::unary);
                    set(Opcode::ByteSwap, &InstructionLowerer::byteSwap);
                    set(Opcode::ZeroExtend, &InstructionLowerer::copy);
                    set(Opcode::Bitcast, &InstructionLowerer::copy);
                    set(Opcode::SignExtend, &InstructionLowerer::signExtend);
                    set(Opcode::Truncate, &InstructionLowerer::truncate);
                    for (const Opcode code : { Opcode::Equal, Opcode::NotEqual, Opcode::LessUnsigned, Opcode::LessEqualUnsigned, Opcode::LessSigned, Opcode::LessEqualSigned })
                    {
                        set(code, &InstructionLowerer::compare);
                    }
                    set(Opcode::Select, &InstructionLowerer::select);
                    for (const Opcode code : { Opcode::AddCarry, Opcode::AddOverflow, Opcode::SubBorrow, Opcode::SubOverflow })
                    {
                        set(code, &InstructionLowerer::flag);
                    }
                    set(Opcode::Load, &InstructionLowerer::load);
                    set(Opcode::Store, &InstructionLowerer::store);
                    set(Opcode::AtomicRMW, &InstructionLowerer::atomic);
                    set(Opcode::CmpXchg, &InstructionLowerer::compareExchange);
                    set(Opcode::Barrier, &InstructionLowerer::nothing);
                    set(Opcode::Fence, &InstructionLowerer::fence);
                    set(Opcode::FaultIf, &InstructionLowerer::faultIf);
                    set(Opcode::ExitIf, &InstructionLowerer::exitIf);
                    return table;
                }();
                return s_Table;
            }

            Type typeOf(std::uint32_t value) const
            {
                return m_Block.Operations[value].DataType;
            }

            // Copies the x87 registers from the image's ST order into FPR's
            // physical order, or back, by the image's TOP.
            void moveRegisters(bool toPhysical)
            {
                x86::Assembler& a = m_Assembler;
                top(s_B);
                for (std::uint32_t physical = 0; physical < 8; physical++)
                {
                    a.mov(s_A.r32(), physical);
                    a.sub(s_A.r32(), s_B.r32());
                    a.and_(s_A.r32(), 7);
                    a.shl(s_A.r32(), 4);
                    const x86::Mem entry = imageEntry(s_A, ImageRegisters, 16);
                    const x86::Mem home = field(offsetof(ThreadContext, FPR) + physical * 16, 16);
                    a.movdqu(s_Vector, toPhysical ? entry : home);
                    a.movdqu(toPhysical ? home : entry, s_Vector);
                }
            }

            // Puts the images back into the host's state, as the guest's.
            void restore()
            {
                x86::Assembler& a = m_Assembler;
                if (m_Registers)
                {
                    moveRegisters(false);
                }
                if (m_Floating)
                {
                    a.fxrstor64(x86::ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, FloatImage))));
                }
                a.push(field(offsetof(ThreadContext, FlagsImage), 8));
                a.popfq();
            }

            // Values.

            // reg, as type: zero-extended from its width.
            void normalize(x86::Gp reg, Type type)
            {
                x86::Assembler& a = m_Assembler;
                switch (bil::bitWidth(type))
                {
                case 1:
                    a.and_(reg.r32(), 1);
                    break;
                case 8:
                    a.movzx(reg.r32(), reg.r8());
                    break;
                case 16:
                    a.movzx(reg.r32(), reg.r16());
                    break;
                case 32:
                    a.mov(reg.r32(), reg.r32());
                    break;
                default:
                    break;
                }
            }

            // reg, of type, sign-extended to 64 bits.
            void widenSigned(x86::Gp reg, Type type)
            {
                x86::Assembler& a = m_Assembler;
                switch (bil::bitWidth(type))
                {
                case 1:
                    a.neg(reg.r64());
                    break;
                case 8:
                    a.movsx(reg.r64(), reg.r8());
                    break;
                case 16:
                    a.movsx(reg.r64(), reg.r16());
                    break;
                case 32:
                    a.movsxd(reg.r64(), reg.r32());
                    break;
                default:
                    break;
                }
            }

            // reg's part of type's width.
            static x86::Gp sized(x86::Gp reg, Type type)
            {
                switch (bil::bitWidth(type))
                {
                case 8:
                    return reg.r8();
                case 16:
                    return reg.r16();
                case 32:
                    return reg.r32();
                default:
                    return reg.r64();
                }
            }

            void loadValue(x86::Gp reg, std::uint32_t value)
            {
                m_Assembler.mov(reg.r64(), cell(value));
            }

            // The result, of type, from reg.
            void storeResult(std::uint32_t index, x86::Gp reg, Type type)
            {
                normalize(reg, type);
                m_Assembler.mov(cell(index), reg.r64());
            }

            void copyCell(std::uint32_t to, std::uint32_t from)
            {
                m_Assembler.movdqu(s_Vector, cell(from, 16));
                m_Assembler.movdqu(cell(to, 16), s_Vector);
            }

            void nothing(std::uint32_t, const Operation&)
            {
            }

            void constant(std::uint32_t index, const Operation& operation)
            {
                m_Assembler.mov(s_A, operation.Immediate);
                m_Assembler.mov(cell(index), s_A);
                // An f80's sign and exponent, in the high half.
                m_Assembler.mov(cellHigh(index), operation.DataType == Type::F80 ? operation.Auxiliary : 0);
            }

            void copy(std::uint32_t index, const Operation& operation)
            {
                if (operation.DataType == Type::V128)
                {
                    copyCell(index, operation.Operands[0]);
                    return;
                }
                loadValue(s_A, operation.Operands[0]);
                m_Assembler.mov(cell(index), s_A);
            }

            void signExtend(std::uint32_t index, const Operation& operation)
            {
                loadValue(s_A, operation.Operands[0]);
                widenSigned(s_A, typeOf(operation.Operands[0]));
                storeResult(index, s_A, operation.DataType);
            }

            void truncate(std::uint32_t index, const Operation& operation)
            {
                loadValue(s_A, operation.Operands[0]);
                storeResult(index, s_A, operation.DataType);
            }

            void extract(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                loadValue(s_A, operation.Operands[0]);
                if (operation.Immediate != 0)
                {
                    a.shr(s_A, static_cast<std::uint32_t>(operation.Immediate));
                }
                const std::uint32_t width = operation.Auxiliary;
                if (width < 32)
                {
                    a.and_(s_A.r32(), static_cast<std::uint32_t>((std::uint64_t{ 1 } << width) - 1));
                }
                else if (width == 32)
                {
                    a.mov(s_A.r32(), s_A.r32());
                }
                else if (width < 64)
                {
                    a.mov(s_B, (std::uint64_t{ 1 } << width) - 1);
                    a.and_(s_A, s_B);
                }
                storeResult(index, s_A, operation.DataType);
            }

            void insert(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const std::uint32_t width = operation.Auxiliary;
                const auto bit = static_cast<std::uint32_t>(operation.Immediate);
                const std::uint64_t low = width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
                loadValue(s_A, operation.Operands[0]);
                loadValue(s_B, operation.Operands[1]);
                if (width < 64)
                {
                    a.mov(s_C, low);
                    a.and_(s_B, s_C);
                }
                if (bit != 0)
                {
                    a.shl(s_B, bit);
                }
                a.mov(s_C, ~(low << bit));
                a.and_(s_A, s_C);
                a.or_(s_A, s_B);
                storeResult(index, s_A, operation.DataType);
            }

            // Integers.

            void binary(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                loadValue(s_A, operation.Operands[0]);
                loadValue(s_B, operation.Operands[1]);
                switch (operation.Code)
                {
                case Opcode::Add:
                    a.add(s_A, s_B);
                    break;
                case Opcode::Sub:
                    a.sub(s_A, s_B);
                    break;
                case Opcode::Mul:
                    a.imul(s_A, s_B);
                    break;
                case Opcode::And:
                    a.and_(s_A, s_B);
                    break;
                case Opcode::Or:
                    a.or_(s_A, s_B);
                    break;
                default:
                    a.xor_(s_A, s_B);
                    break;
                }
                storeResult(index, s_A, operation.DataType);
            }

            // By CL, borrowed from the guest's ECX.
            void shift(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                a.mov(s_Saved, x86::rcx);
                a.mov(x86::ecx, cell(operation.Operands[1], 4));
                a.and_(x86::ecx, bil::bitWidth(operation.DataType) - 1);
                loadValue(s_A, operation.Operands[0]);
                switch (operation.Code)
                {
                case Opcode::ShiftLeft:
                    a.shl(s_A, x86::cl);
                    break;
                case Opcode::ShiftRight:
                    a.shr(s_A, x86::cl);
                    break;
                case Opcode::ShiftRightArithmetic:
                    widenSigned(s_A, operation.DataType);
                    a.sar(s_A, x86::cl);
                    break;
                case Opcode::RotateLeft:
                    a.rol(sized(s_A, operation.DataType), x86::cl);
                    break;
                default:
                    a.ror(sized(s_A, operation.DataType), x86::cl);
                    break;
                }
                a.mov(x86::rcx, s_Saved);
                storeResult(index, s_A, operation.DataType);
            }

            void unary(std::uint32_t index, const Operation& operation)
            {
                loadValue(s_A, operation.Operands[0]);
                if (operation.Code == Opcode::Neg)
                {
                    m_Assembler.neg(s_A);
                }
                else
                {
                    m_Assembler.not_(s_A);
                }
                storeResult(index, s_A, operation.DataType);
            }

            void byteSwap(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                loadValue(s_A, operation.Operands[0]);
                if (operation.DataType == Type::I16)
                {
                    a.rol(s_A.r16(), 8);
                }
                else
                {
                    a.bswap(sized(s_A, operation.DataType));
                }
                storeResult(index, s_A, operation.DataType);
            }

            void compare(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const Type type = typeOf(operation.Operands[0]);
                loadValue(s_A, operation.Operands[0]);
                loadValue(s_B, operation.Operands[1]);
                const bool isSigned = operation.Code == Opcode::LessSigned || operation.Code == Opcode::LessEqualSigned;
                if (isSigned)
                {
                    widenSigned(s_A, type);
                    widenSigned(s_B, type);
                }
                a.cmp(s_A, s_B);
                x86::CondCode condition = x86::CondCode::kE;
                switch (operation.Code)
                {
                case Opcode::NotEqual:
                    condition = x86::CondCode::kNE;
                    break;
                case Opcode::LessUnsigned:
                    condition = x86::CondCode::kB;
                    break;
                case Opcode::LessEqualUnsigned:
                    condition = x86::CondCode::kBE;
                    break;
                case Opcode::LessSigned:
                    condition = x86::CondCode::kL;
                    break;
                case Opcode::LessEqualSigned:
                    condition = x86::CondCode::kLE;
                    break;
                default:
                    break;
                }
                a.set(condition, s_A.r8());
                storeResult(index, s_A, Type::I1);
            }

            void select(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                Label second = a.new_label();
                Label done = a.new_label();
                a.cmp(cell(operation.Operands[0], 1), 0);
                a.je(second);
                a.movdqu(s_Vector, cell(operation.Operands[1], 16));
                a.jmp(done);
                a.bind(second);
                a.movdqu(s_Vector, cell(operation.Operands[2], 16));
                a.bind(done);
                a.movdqu(cell(index, 16), s_Vector);
            }

            // The carry and overflow of the host's own add and subtract with carry in.
            void flag(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const Type type = typeOf(operation.Operands[0]);
                loadValue(s_A, operation.Operands[0]);
                loadValue(s_B, operation.Operands[1]);
                a.bt(cell(operation.Operands[2], 4), 0);
                if (operation.Code == Opcode::AddCarry || operation.Code == Opcode::AddOverflow)
                {
                    a.adc(sized(s_A, type), sized(s_B, type));
                }
                else
                {
                    a.sbb(sized(s_A, type), sized(s_B, type));
                }
                const bool overflow = operation.Code == Opcode::AddOverflow || operation.Code == Opcode::SubOverflow;
                a.set(overflow ? x86::CondCode::kO : x86::CondCode::kC, s_A.r8());
                storeResult(index, s_A, Type::I1);
            }

            // Memory.

            // The guest memory at the address value, of size bytes; its address stays in B.
            x86::Mem guestMemory(std::uint32_t value, std::uint32_t size)
            {
                m_Assembler.mov(s_B.r32(), cell(value, 4));
                if (m_Based)
                {
                    return x86::ptr(x86::r12, s_B, 0, 0, size);
                }
                return x86::ptr(s_B, 0, size);
            }

            // Marks the pages of the size bytes at the address in B as written: see
            // amd64/WriteMarks.hpp.
            void markWritten(std::uint32_t size)
            {
                x86::Assembler& a = m_Assembler;
                a.mov(s_C.r32(), s_B.r32());
                a.lea(s_Saved.r32(), x86::ptr(s_B, static_cast<std::int32_t>(size - 1)));
                a.shr(s_C.r32(), GuestWrites::PageShift);
                a.shr(s_Saved.r32(), GuestWrites::PageShift);
                a.mov(x86::byte_ptr(marks::Map.r64(), s_C.r64()), GuestWrites::Written);
                a.mov(x86::byte_ptr(marks::Map.r64(), s_Saved.r64()), GuestWrites::Written);
            }

            void load(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const std::uint32_t size = bil::bitWidth(operation.DataType) / 8;
                const x86::Mem memory = guestMemory(operation.Operands[0], size);
                switch (size)
                {
                case 1:
                case 2:
                    a.movzx(s_A.r32(), memory);
                    break;
                case 4:
                    a.mov(s_A.r32(), memory);
                    break;
                case 8:
                    a.mov(s_A, memory);
                    break;
                default:
                    a.movdqu(s_Vector, memory);
                    a.movdqu(cell(index, 16), s_Vector);
                    return;
                }
                a.mov(cell(index), s_A);
            }

            void store(std::uint32_t, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const Type type = typeOf(operation.Operands[1]);
                const std::uint32_t size = bil::bitWidth(type) / 8;
                if (size == 16)
                {
                    a.movdqu(s_Vector, cell(operation.Operands[1], 16));
                }
                else
                {
                    loadValue(s_A, operation.Operands[1]);
                }
                const x86::Mem memory = guestMemory(operation.Operands[0], size);
                if (size == 16)
                {
                    a.movdqu(memory, s_Vector);
                }
                else
                {
                    a.mov(memory, sized(s_A, type));
                }
                markWritten(size);
            }

            // RAX is the guest's EAX, and is borrowed where the access compares with it.
            void atomic(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const Type type = operation.DataType;
                const std::uint32_t size = bil::bitWidth(type) / 8;
                const auto atomic = static_cast<bil::AtomicOperation>(operation.Immediate);
                if (atomic == bil::AtomicOperation::Add || atomic == bil::AtomicOperation::Exchange)
                {
                    loadValue(s_A, operation.Operands[1]);
                    const x86::Mem memory = guestMemory(operation.Operands[0], size);
                    if (atomic == bil::AtomicOperation::Add)
                    {
                        a.lock().xadd(memory, sized(s_A, type));
                    }
                    else
                    {
                        a.xchg(memory, sized(s_A, type));
                    }
                    storeResult(index, s_A, type);
                    markWritten(size);
                    return;
                }
                a.mov(s_Saved, x86::rax);
                const x86::Mem memory = guestMemory(operation.Operands[0], size);
                if (size < 4)
                {
                    a.movzx(x86::eax, memory);
                }
                else
                {
                    a.mov(sized(x86::rax, type), memory);
                }
                Label retry = a.new_label();
                a.bind(retry);
                a.mov(s_A, x86::rax);
                switch (atomic)
                {
                case bil::AtomicOperation::And:
                    a.and_(s_A, cell(operation.Operands[1]));
                    break;
                case bil::AtomicOperation::Or:
                    a.or_(s_A, cell(operation.Operands[1]));
                    break;
                default:
                    a.xor_(s_A, cell(operation.Operands[1]));
                    break;
                }
                a.lock().cmpxchg(memory, sized(s_A, type), sized(x86::rax, type));
                a.jnz(retry);
                a.mov(s_A, x86::rax);
                a.mov(x86::rax, s_Saved);
                storeResult(index, s_A, type);
                markWritten(size);
            }

            void compareExchange(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const Type type = operation.DataType;
                const std::uint32_t size = bil::bitWidth(type) / 8;
                a.mov(s_Saved, x86::rax);
                a.mov(x86::rax, cell(operation.Operands[1]));
                loadValue(s_A, operation.Operands[2]);
                const x86::Mem memory = guestMemory(operation.Operands[0], size);
                a.lock().cmpxchg(memory, sized(s_A, type), sized(x86::rax, type));
                a.mov(s_A, x86::rax);
                a.mov(x86::rax, s_Saved);
                storeResult(index, s_A, type);
                markWritten(size);
            }

            void fence(std::uint32_t, const Operation&)
            {
                m_Assembler.mfence();
            }

            // State.

            void readRegister(std::uint32_t slot, x86::Gp reg)
            {
                x86::Assembler& a = m_Assembler;
                if (slot != slots::ESP)
                {
                    a.mov(reg.r32(), x86::gpd(slot));
                    return;
                }
                if (m_Based)
                {
                    a.mov(reg.r64(), x86::r9);
                    a.sub(reg.r64(), x86::r12);
                    a.mov(reg.r32(), reg.r32());
                }
                else
                {
                    a.mov(reg.r32(), x86::r9d);
                }
            }

            void writeRegister(std::uint32_t slot, std::uint32_t value)
            {
                x86::Assembler& a = m_Assembler;
                if (slot != slots::ESP)
                {
                    a.mov(x86::gpd(slot), cell(value, 4));
                }
                else if (m_Based)
                {
                    a.mov(s_A.r32(), cell(value, 4));
                    a.lea(x86::r9, x86::ptr(x86::r12, s_A));
                }
                else
                {
                    a.mov(x86::r9d, cell(value, 4));
                }
            }

            // TOP, from the image, into reg.
            void top(x86::Gp reg)
            {
                m_Assembler.movzx(reg.r32(), image(ImageStatus, 2));
                m_Assembler.shr(reg.r32(), TopShift);
                m_Assembler.and_(reg.r32(), 7);
            }

            // The x87 register whose physical number is in C, of size bytes, in FPR; A
            // holds its offset there.
            x86::Mem physicalRegister(std::uint32_t at, std::uint32_t size)
            {
                m_Assembler.mov(s_A.r32(), s_C.r32());
                m_Assembler.shl(s_A.r32(), 4);
                return x86::ptr(s_Context, s_A.r64(), 0, static_cast<std::int32_t>(offsetof(ThreadContext, FPR) + at), size);
            }

            // Element C of the array that starts at slot first, read into the result.
            void readElement(std::uint32_t index, std::uint32_t first)
            {
                x86::Assembler& a = m_Assembler;
                if (first == slots::XMM)
                {
                    a.mov(s_A.r32(), s_C.r32());
                    a.shl(s_A.r32(), 4);
                    a.movdqu(s_Vector, imageEntry(s_A, ImageXMM, 16));
                    a.movdqu(cell(index, 16), s_Vector);
                    return;
                }
                if (first == slots::FPR)
                {
                    // An f80, its sign and exponent alone in the high half.
                    a.mov(s_A, physicalRegister(0, 8));
                    a.mov(cell(index), s_A);
                    a.movzx(s_B.r32(), physicalRegister(8, 2));
                    a.mov(cellHigh(index), s_B);
                }
                else
                {
                    a.mov(s_A, physicalRegister(0, 8));
                    a.mov(cell(index), s_A);
                }
            }

            // Element C of the array that starts at slot first, written from value.
            void writeElement(std::uint32_t first, std::uint32_t value)
            {
                x86::Assembler& a = m_Assembler;
                if (first == slots::XMM)
                {
                    a.mov(s_A.r32(), s_C.r32());
                    a.shl(s_A.r32(), 4);
                    a.movdqu(s_Vector, cell(value, 16));
                    a.movdqu(imageEntry(s_A, ImageXMM, 16), s_Vector);
                    return;
                }
                if (first == slots::FPR)
                {
                    a.mov(s_B, cell(value));
                    a.mov(physicalRegister(0, 8), s_B);
                    a.mov(s_B.r32(), cellHigh(value, 4));
                    a.mov(physicalRegister(8, 2), s_B.r16());
                    return;
                }
                // An MMX register, its exponent all ones; what it does to TOP and the tags
                // the lifter writes.
                a.mov(s_B, cell(value));
                a.mov(physicalRegister(0, 8), s_B);
                a.mov(physicalRegister(8, 2), 0xFFFF);
            }

            // The floating slot's value from the image into the result.
            void readFloating(std::uint32_t index, std::uint32_t slot)
            {
                x86::Assembler& a = m_Assembler;
                switch (slot)
                {
                case slots::FPUTop:
                    top(s_A);
                    break;
                case slots::C0:
                case slots::C1:
                case slots::C2:
                case slots::C3:
                    a.movzx(s_A.r32(), image(ImageStatus, 2));
                    a.shr(s_A.r32(), bitOf(slot, offsetof(ThreadContext, FPUStatus)));
                    a.and_(s_A.r32(), 1);
                    break;
                case slots::FPUControl:
                    a.movzx(s_A.r32(), image(ImageControl, 2));
                    break;
                case slots::MXCSR:
                    a.mov(s_A.r32(), image(ImageMXCSR, 4));
                    break;
                case slots::FPUTags:
                    a.movzx(s_A.r32(), image(ImageTags, 1));
                    break;
                default: {
                    const std::uint32_t first = arrayOf(slot);
                    a.mov(s_C.r32(), slot - first);
                    readElement(index, first);
                    return;
                }
                }
                a.mov(cell(index), s_A);
            }

            void writeFloating(std::uint32_t slot, std::uint32_t value)
            {
                x86::Assembler& a = m_Assembler;
                switch (slot)
                {
                case slots::FPUTop:
                    writeTop(value);
                    return;
                case slots::C0:
                case slots::C1:
                case slots::C2:
                case slots::C3: {
                    const std::uint32_t bit = bitOf(slot, offsetof(ThreadContext, FPUStatus));
                    a.movzx(s_B.r32(), image(ImageStatus, 2));
                    a.and_(s_B.r32(), ~(1u << bit));
                    a.mov(s_A.r32(), cell(value, 4));
                    a.and_(s_A.r32(), 1);
                    a.shl(s_A.r32(), bit);
                    a.or_(s_B.r32(), s_A.r32());
                    a.mov(image(ImageStatus, 2), s_B.r16());
                    return;
                }
                case slots::FPUControl:
                    a.mov(s_A.r32(), cell(value, 4));
                    a.mov(image(ImageControl, 2), s_A.r16());
                    return;
                case slots::MXCSR:
                    // Its upper half is reserved: FXRSTOR faults on any bit there.
                    a.mov(s_A.r32(), cell(value, 4));
                    a.and_(s_A.r32(), 0xFFFF);
                    a.mov(image(ImageMXCSR, 4), s_A.r32());
                    return;
                case slots::FPUTags:
                    a.mov(s_A.r32(), cell(value, 4));
                    a.mov(image(ImageTags, 1), s_A.r8());
                    return;
                default: {
                    const std::uint32_t first = arrayOf(slot);
                    a.mov(s_C.r32(), slot - first);
                    writeElement(first, value);
                    return;
                }
                }
            }

            // A new TOP; what popping does to the tags the lifter writes.
            void writeTop(std::uint32_t value)
            {
                x86::Assembler& a = m_Assembler;
                a.mov(s_A.r32(), cell(value, 4));
                a.and_(s_A.r32(), 7);
                a.movzx(s_B.r32(), image(ImageStatus, 2));
                a.and_(s_B.r32(), ~TopMask);
                a.shl(s_A.r32(), TopShift);
                a.or_(s_B.r32(), s_A.r32());
                a.mov(image(ImageStatus, 2), s_B.r16());
            }

            void getState(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                if (slot <= slots::EDI)
                {
                    readRegister(slot, s_A);
                }
                else if (isFlag(slot))
                {
                    a.mov(s_A, field(offsetof(ThreadContext, FlagsImage), 8));
                    a.shr(s_A, bitOf(slot, offsetof(ThreadContext, EFLAGS)));
                    a.and_(s_A.r32(), 1);
                }
                else if (isFloating(slot))
                {
                    readFloating(index, slot);
                    return;
                }
                else
                {
                    // At its home in the context.
                    const std::uint32_t offset = lift::guestLayout().slot(slot).Home.Offset;
                    switch (bil::bitWidth(operation.DataType))
                    {
                    case 8:
                    case 16:
                        a.movzx(s_A.r32(), field(offset, bil::bitWidth(operation.DataType) / 8));
                        break;
                    case 32:
                        a.mov(s_A.r32(), field(offset, 4));
                        break;
                    default:
                        a.mov(s_A, field(offset, 8));
                        break;
                    }
                }
                a.mov(cell(index), s_A);
            }

            void setState(std::uint32_t, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                const std::uint32_t value = operation.Operands[0];
                if (slot <= slots::EDI)
                {
                    writeRegister(slot, value);
                }
                else if (isFlag(slot))
                {
                    const std::uint32_t bit = bitOf(slot, offsetof(ThreadContext, EFLAGS));
                    const x86::Mem flags = field(offsetof(ThreadContext, FlagsImage), 4);
                    a.and_(flags, static_cast<std::int32_t>(~(1u << bit)));
                    a.mov(s_A.r32(), cell(value, 4));
                    a.and_(s_A.r32(), 1);
                    a.shl(s_A.r32(), bit);
                    a.or_(flags, s_A.r32());
                }
                else if (isFloating(slot))
                {
                    writeFloating(slot, value);
                }
                else
                {
                    const std::uint32_t offset = lift::guestLayout().slot(slot).Home.Offset;
                    const Type type = typeOf(value);
                    loadValue(s_A, value);
                    a.mov(field(offset, bil::bitWidth(type) / 8), sized(s_A, type));
                }
            }

            // The index operand, modulo the array's eight, into C.
            void elementIndex(const Operation& operation)
            {
                m_Assembler.mov(s_C.r32(), cell(operation.Operands[0], 4));
                m_Assembler.and_(s_C.r32(), 7);
            }

            void getStateAt(std::uint32_t index, const Operation& operation)
            {
                elementIndex(operation);
                readElement(index, static_cast<std::uint32_t>(operation.Immediate));
            }

            void setStateAt(std::uint32_t, const Operation& operation)
            {
                elementIndex(operation);
                writeElement(static_cast<std::uint32_t>(operation.Immediate), operation.Operands[1]);
            }

            // Leaving.

            // Branches past what follows unless the i1 value is set.
            Label unless(std::uint32_t value)
            {
                Label skip = m_Assembler.new_label();
                m_Assembler.cmp(cell(value, 1), 0);
                m_Assembler.je(skip);
                return skip;
            }

            void faultIf(std::uint32_t, const Operation& operation)
            {
                const Label skip = unless(operation.Operands[0]);
                restore();
                m_Assembler.mov(field(offsetof(ThreadContext, Stop), 4), static_cast<std::uint32_t>(StopReason::Fault));
                m_Assembler.mov(field(offsetof(ThreadContext, Fault), 4), static_cast<std::uint32_t>(operation.Immediate));
                m_Translation.exit(operation.Source);
                m_Assembler.bind(skip);
            }

            void exitIf(std::uint32_t, const Operation& operation)
            {
                const Label skip = unless(operation.Operands[0]);
                restore();
                m_Translation.jump(static_cast<Address>(operation.Immediate));
                m_Assembler.bind(skip);
            }

            Outcome terminate(const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const auto target = static_cast<Address>(operation.Immediate);
                switch (operation.Code)
                {
                case Opcode::Jump:
                    restore();
                    if (m_Continues && target == m_Next)
                    {
                        return Outcome::Continue;
                    }
                    m_Translation.jump(target);
                    return Outcome::EndBlock;
                case Opcode::Branch: {
                    const Label notTaken = unless(operation.Operands[0]);
                    restore();
                    m_Translation.jump(target);
                    a.bind(notTaken);
                    restore();
                    m_Translation.jump(static_cast<Address>(operation.Auxiliary));
                    return Outcome::EndBlock;
                }
                case Opcode::Exit:
                    restore();
                    m_Translation.exit(target);
                    return Outcome::EndBlock;
                case Opcode::Indirect:
                    restore();
                    a.mov(x86::r14d, cell(operation.Operands[0], 4));
                    m_Translation.indirect();
                    return Outcome::EndBlock;
                case Opcode::Call:
                    restore();
                    m_Translation.call(target, static_cast<Address>(operation.Auxiliary));
                    return Outcome::Continue;
                case Opcode::CallIndirect:
                    restore();
                    a.mov(x86::r14d, cell(operation.Operands[0], 4));
                    m_Translation.call(std::nullopt, static_cast<Address>(operation.Auxiliary));
                    return Outcome::Continue;
                case Opcode::Return:
                    restore();
                    a.mov(x86::r14d, cell(operation.Operands[0], 4));
                    m_Translation.returnTo();
                    return Outcome::EndBlock;
                default:
                    restore();
                    m_Translation.stop(static_cast<StopReason>(operation.Immediate), operation.Source);
                    return Outcome::EndBlock;
                }
            }

            // The operation's interpreter handler, through the helper stub. Division may stop the
            // thread, which leaves as the handler says.
            void helper(std::uint32_t index, const Operation& operation)
            {
                x86::Assembler& a = m_Assembler;
                const bil::Instruction& instruction = m_Prepared.Instructions[index];
                const x86::Mem data = m_Translation.constant(std::as_bytes(std::span(&instruction, 1)), alignof(bil::Instruction));
                a.lea(s_A, data);
                a.mov(s_C, reinterpret_cast<std::uint64_t>(&runOperation));
                a.call(field(offsetof(ThreadContext, HelperStub), 8));
                const bool stops = operation.Code == Opcode::DivUnsigned || operation.Code == Opcode::DivSigned || operation.Code == Opcode::RemUnsigned || operation.Code == Opcode::RemSigned;
                if (stops)
                {
                    Label going = a.new_label();
                    a.cmp(field(offsetof(ThreadContext, Stop), 4), static_cast<std::uint32_t>(StopReason::None));
                    a.je(going);
                    restore();
                    m_Translation.exit(operation.Source);
                    a.bind(going);
                }
            }

            Translation& m_Translation;
            x86::Assembler& m_Assembler;
            const bil::Block& m_Block;
            const bil::PreparedBlock& m_Prepared;
            Address m_Next;
            bool m_Continues;
            bool m_Based;
            // Whether the instruction reads or writes floating state, which is in the image,
            // and x87 or MMX registers or TOP, which take the registers in physical order.
            bool m_Floating = false;
            bool m_Registers = false;
        };
    }

    bool lowerable(const bil::Block& block) noexcept
    {
        if (block.Operations.size() > LoweredValueCount)
        {
            return false;
        }
        for (const Operation& operation : block.Operations)
        {
            if (operation.Code == Opcode::Stop && (static_cast<StopReason>(operation.Immediate) == StopReason::UnsupportedInstruction || static_cast<StopReason>(operation.Immediate) == StopReason::UndecodableInstruction))
            {
                return false;
            }
        }
        return true;
    }

    Outcome lowerInstruction(Translation& translation, const bil::Block& block, const bil::PreparedBlock& prepared, Address next, bool continues)
    {
        return InstructionLowerer(translation, block, prepared, next, continues).lower();
    }
}
