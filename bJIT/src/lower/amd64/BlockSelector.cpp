#include "lower/amd64/BlockSelector.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/StringIdiom.hpp"
#include "lift/i386/TitleLayout.hpp"
#include "lower/amd64/StringForm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;
        using bil::FlagIdiom;
        using bil::FlagMatch;
        using bil::Op;
        using bil::Opcode;
        using bil::Type;
        using Kind = MachineInstruction::Kind;
        namespace slots = lift::slots;

        constexpr std::uint32_t Nothing = 0xFFFFFFFF;
        // A slot's value where the region began, which a copy took from its home.
        constexpr std::uint32_t AtEntry = 0xFFFFFFFE;
        constexpr std::uint32_t RegisterCount = 8;

        // The host register each title register is kept in, by slot.
        constexpr std::uint8_t HomeTable[RegisterCount] = { 0, 1, 2, 3, 9, 5, 6, 7 };

        // The title's XMM registers, each in the host's of its number: from bit 16 of a
        // RegisterMask.
        constexpr std::uint32_t VectorCount = 8;
        constexpr std::uint32_t FirstVectorHost = 16;
        constexpr RegisterMask AllVectorHomes = 0xFFu << FirstVectorHost;

        constexpr RegisterMask AllHomes = 0b1110'1111u | (1u << 9) | AllVectorHomes;

        // What an instruction run as it is may write besides the homes of the title
        // registers it writes: R8, R11 to R14, and XMM8 to XMM15.
        constexpr RegisterMask NativeScratch = (1u << 8) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 14) | 0xFF00'0000u;

        // The status flags, as selection tracks them, and their slots.
        constexpr std::uint32_t FlagCount = 6;
        constexpr std::uint32_t FlagSlotTable[FlagCount] = { slots::CF, slots::PF, slots::AF, slots::ZF, slots::SF, slots::OF };

        enum : std::uint32_t
        {
            Carry,
            Parity,
            Adjust,
            Zero,
            Sign,
            Overflow
        };

        constexpr std::uint8_t AllFlags = 0x3F;

        constexpr std::uint8_t bitOf(std::uint32_t flag)
        {
            return static_cast<std::uint8_t>(1u << flag);
        }

        // The condition code that holds where a flag is set, or none for AF.
        constexpr std::optional<x86::CondCode> FlagConditionTable[FlagCount] = { x86::CondCode::kC, x86::CondCode::kP, std::nullopt, x86::CondCode::kZ, x86::CondCode::kS, x86::CondCode::kO };

        std::optional<std::uint32_t> flagOfSlot(std::uint32_t slot)
        {
            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
            {
                if (FlagSlotTable[flag] == slot)
                {
                    return flag;
                }
            }
            return std::nullopt;
        }

        bool isRegisterSlot(std::uint32_t slot)
        {
            return slot < RegisterCount;
        }

        bool isVectorSlot(std::uint32_t slot)
        {
            return slot >= slots::XMM && slot < slots::XMM + VectorCount;
        }

        // The host register a title register or XMM register is kept in, by its bit.
        std::uint8_t homeOf(std::uint32_t slot)
        {
            return isVectorSlot(slot) ? static_cast<std::uint8_t>(FirstVectorHost + slot - slots::XMM) : HomeTable[slot];
        }

        // The values XMM registers hold: whole vectors, and singles in their low lane.
        bool isVectorType(Type type)
        {
            return type == Type::V128 || type == Type::F32;
        }

        // The ops the block selector has patterns for, as the lifter writes them.
        constexpr Opcode SelectableTable[] = {
            Opcode::Const,
            Opcode::GetState,
            Opcode::SetState,
            Opcode::Extract,
            Opcode::Insert,
            Opcode::ShiftLeft,
            Opcode::ShiftRight,
            Opcode::ShiftRightArithmetic,
            Opcode::RotateLeft,
            Opcode::RotateRight,
            Opcode::Mul,
            Opcode::Add,
            Opcode::Sub,
            Opcode::And,
            Opcode::Or,
            Opcode::Xor,
            Opcode::Neg,
            Opcode::Not,
            Opcode::PopCount,
            Opcode::ZeroExtend,
            Opcode::SignExtend,
            Opcode::Truncate,
            Opcode::Equal,
            Opcode::NotEqual,
            Opcode::Select,
            Opcode::AddCarry,
            Opcode::AddOverflow,
            Opcode::SubBorrow,
            Opcode::SubOverflow,
            Opcode::Load,
            Opcode::Store,
            Opcode::Barrier,
            // SSE, on XMM registers and singles.
            Opcode::ExtractLane,
            Opcode::InsertLane,
            Opcode::FAdd,
            Opcode::FSub,
            Opcode::FMul,
            Opcode::FDiv,
            Opcode::FMin,
            Opcode::FMax,
            Opcode::FSqrt,
            Opcode::FRecip,
            Opcode::FRSqrt,
            Opcode::FRound,
            Opcode::FloatToInt,
            Opcode::IntToFloat,
            Opcode::FCmpEqual,
            Opcode::FCmpLess,
            Opcode::FCmpUnordered,
            Opcode::VAdd,
            Opcode::VSub,
            Opcode::VMul,
            Opcode::VDiv,
            Opcode::VMin,
            Opcode::VMax,
            Opcode::VSqrt,
            Opcode::VRecip,
            Opcode::VRSqrt,
            Opcode::VAnd,
            Opcode::VOr,
            Opcode::VXor,
            Opcode::VAndNot,
            Opcode::VUnpackLow,
            Opcode::VUnpackHigh,
            Opcode::VFCmp,
            Opcode::VShuffle,
            Opcode::SignMask,
            // Only as DIV and IDIV: see divisionIn.
            Opcode::DivUnsigned,
            Opcode::DivSigned,
            Opcode::RemUnsigned,
            Opcode::RemSigned,
            Opcode::FaultIf,
            Opcode::Jump,
            Opcode::Branch,
            Opcode::Exit,
            Opcode::Indirect,
            Opcode::Call,
            Opcode::CallIndirect,
            Opcode::Return,
            Opcode::Stop,
        };

        // DIV and IDIV of EDX:EAX by a 32-bit operand, as Lifter::divide lifts them: the
        // quotient and remainder of or(shl(zext(High), 32), zext(Low)) by ext(Divisor), and
        // the fault where the quotient does not fit, which the host's #DE is too.
        struct Division
        {
            std::uint32_t Quotient = Nothing;
            std::uint32_t Remainder = Nothing;
            std::uint32_t High = Nothing;
            std::uint32_t Low = Nothing;
            std::uint32_t Divisor = Nothing;
            bool Signed = false;
        };

        // The division the ops from first up to end are, where they are one.
        std::optional<Division> divisionIn(const bil::Block& block, std::uint32_t first, std::uint32_t end)
        {
            Division division;
            std::uint32_t faults = 0;
            for (std::uint32_t i = first; i < end; i++)
            {
                const Opcode code = block.Ops[i].Code;
                if (code == Opcode::DivUnsigned || code == Opcode::DivSigned)
                {
                    if (division.Quotient != Nothing)
                    {
                        return std::nullopt;
                    }
                    division.Quotient = i;
                    division.Signed = code == Opcode::DivSigned;
                }
                else if (code == Opcode::RemUnsigned || code == Opcode::RemSigned)
                {
                    division.Remainder = i;
                }
                faults += code == Opcode::FaultIf ? 1 : 0;
            }
            if (division.Quotient == Nothing || faults != 1)
            {
                return std::nullopt;
            }
            const Op& quotient = block.Ops[division.Quotient];
            const auto extendedFrom = [&](std::uint32_t value, Opcode code)
            {
                const Op& op = block.Ops[value];
                return op.Code == code && block.Ops[op.Operands[0]].DataType == Type::I32 ? op.Operands[0] : Nothing;
            };
            const Op& dividend = block.Ops[quotient.Operands[0]];
            if (quotient.DataType != Type::I64 || dividend.Code != Opcode::Or)
            {
                return std::nullopt;
            }
            const Op& high = block.Ops[dividend.Operands[0]];
            if (high.Code != Opcode::ShiftLeft || !bil::isConstant(block, high.Operands[1], 32))
            {
                return std::nullopt;
            }
            division.High = extendedFrom(high.Operands[0], Opcode::ZeroExtend);
            division.Low = extendedFrom(dividend.Operands[1], Opcode::ZeroExtend);
            division.Divisor = extendedFrom(quotient.Operands[1], division.Signed ? Opcode::SignExtend : Opcode::ZeroExtend);
            if (division.High == Nothing || division.Low == Nothing || division.Divisor == Nothing)
            {
                return std::nullopt;
            }
            if (division.Remainder != Nothing)
            {
                const Op& remainder = block.Ops[division.Remainder];
                const Opcode expected = division.Signed ? Opcode::RemSigned : Opcode::RemUnsigned;
                if (remainder.Code != expected || remainder.Operands[0] != quotient.Operands[0] || remainder.Operands[1] != quotient.Operands[1])
                {
                    return std::nullopt;
                }
            }
            return division;
        }

        // The forms of host instruction that set the flags of a title instruction.
        enum class Form : std::uint8_t
        {
            None,
            Add,
            Sub,
            AddCarry,
            SubBorrow,
            Increment,
            Decrement,
            And,
            Or,
            Xor,
            Negate,
            // IMUL's low half, and shifts and rotates by a constant: their groups say which
            // flags they define.
            Multiply,
            ShiftLeft,
            ShiftRight,
            ShiftRightArithmetic,
            RotateLeft,
            RotateRight,
            // COMISS and UCOMISS, which set the flags alike with exceptions masked.
            FloatCompare
        };

        struct FormInfo
        {
            InstId Id;
            // The flags it sets, and those it leaves undefined.
            std::uint8_t Defined;
            std::uint8_t Undefined;
        };

        constexpr FormInfo FormTable[] = {
            { x86::Inst::kIdNone, 0, 0 },
            { x86::Inst::kIdAdd, AllFlags, 0 },
            { x86::Inst::kIdSub, AllFlags, 0 },
            { x86::Inst::kIdAdc, AllFlags, 0 },
            { x86::Inst::kIdSbb, AllFlags, 0 },
            { x86::Inst::kIdInc, AllFlags & ~bitOf(Carry), 0 },
            { x86::Inst::kIdDec, AllFlags & ~bitOf(Carry), 0 },
            { x86::Inst::kIdAnd, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdOr, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdXor, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdNeg, AllFlags, 0 },
            { x86::Inst::kIdImul, 0, 0 },
            { x86::Inst::kIdShl, 0, 0 },
            { x86::Inst::kIdShr, 0, 0 },
            { x86::Inst::kIdSar, 0, 0 },
            { x86::Inst::kIdRol, 0, 0 },
            { x86::Inst::kIdRor, 0, 0 },
            { x86::Inst::kIdComiss, AllFlags, 0 },
        };

        const FormInfo& infoOf(Form form)
        {
            return FormTable[static_cast<std::size_t>(form)];
        }

        // The flags of one title instruction: the host instruction that sets them, what it
        // computes from, and the values the lifter wrote them with.
        struct Group
        {
            Form Kind = Form::None;
            std::uint32_t Left = Nothing;
            std::uint32_t Right = Nothing;
            std::uint32_t CarryIn = Nothing;
            std::uint32_t Result = Nothing;
            // A shift's or rotate's count.
            std::uint32_t Count = 0;
            std::array<std::uint32_t, FlagCount> Written{ Nothing, Nothing, Nothing, Nothing, Nothing, Nothing };
            std::uint8_t Mask = 0;
            // The flags its host instruction sets as the title's does, and those it leaves
            // undefined.
            std::uint8_t Defined = 0;
            std::uint8_t Undefined = 0;
            bool Emitted = false;
        };

        // What the lifter computes shifts and IMUL from, wider than their result.
        struct WideShape
        {
            Form Kind = Form::None;
            std::uint32_t Left = Nothing;
            std::uint32_t Right = Nothing;
            std::uint32_t Count = 0;
            // For SHR and SAR, the value shifted one bit short, whose bit 0 is CF.
            std::uint32_t Shifted = Nothing;
        };

        // What RFLAGS holds for one flag.
        struct Held
        {
            enum class Kind : std::uint8_t
            {
                // Its value where the region began.
                Entry,
                // Value Op, which the selected code of Instruction set.
                Value,
                // What Instruction's host code left there, which the title's leaves
                // undefined: any value the lifter wrote for that instruction, or Op, the
                // value the slot had, where the lifter left it as it was.
                Undefined,
                // What Instruction's host code left there, which nothing may read.
                Garbage
            };

            Kind What = Kind::Entry;
            std::uint32_t Op = Nothing;
            std::uint32_t Instruction = Nothing;
        };

        constexpr std::int64_t PageSize = std::int64_t{ 1 } << TitleWrites::PageShift;

        // Marks of stores not made yet: the pages of [base + index << shift + First, that
        // + End - First).
        struct PendingMarks
        {
            std::uint32_t Base = 0;
            std::uint32_t Index = 0;
            std::uint32_t Shift = 0;
            std::int64_t First = 0;
            std::int64_t End = 0;
        };

        // The title registers and flags something sees at their homes, as masks: registers
        // by slot, flags by bitOf.
        struct Seen
        {
            std::uint8_t Registers = 0xFF;
            std::uint8_t Flags = AllFlags;
            std::uint8_t Vectors = 0xFF;
        };

        Seen seenOf(std::uint64_t named)
        {
            Seen seen{ .Registers = static_cast<std::uint8_t>(named & 0xFF), .Flags = 0, .Vectors = static_cast<std::uint8_t>((named >> slots::XMM) & 0xFF) };
            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
            {
                if (((named >> FlagSlotTable[flag]) & 1) != 0)
                {
                    seen.Flags |= bitOf(flag);
                }
            }
            return seen;
        }

        RegisterMask vectorHomesOf(std::uint8_t vectors)
        {
            return RegisterMask{ vectors } << FirstVectorHost;
        }

        RegisterMask homesOf(std::uint8_t registers)
        {
            RegisterMask homes = 0;
            for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
            {
                if ((registers & (1u << slot)) != 0)
                {
                    homes |= 1u << HomeTable[slot];
                }
            }
            return homes;
        }

        // Sums of up to two values' registers, one shifted, and a displacement.
        struct AddressForm
        {
            std::uint32_t Base = Nothing;
            std::uint32_t Index = Nothing;
            std::uint32_t Shift = 0;
            std::uint32_t Displacement = 0;
            bool Stack = false;
        };

        x86::Vec vecOf(std::uint32_t reg)
        {
            return x86::Vec::make_xmm(Operand_::virt_index_to_virt_id(reg));
        }

        x86::Gp gpOf(std::uint32_t reg, std::uint32_t width)
        {
            const std::uint32_t id = Operand_::virt_index_to_virt_id(reg);
            switch (width)
            {
            case 8:
                return x86::Gp::make_r8(id);
            case 16:
                return x86::Gp::make_r16(id);
            case 64:
                return x86::Gp::make_r64(id);
            default:
                return x86::Gp::make_r32(id);
            }
        }

        std::uint32_t widthOf(Type type)
        {
            const std::uint32_t width = bil::bitWidth(type);
            return width < 8 ? 8 : width;
        }

        class BlockSelector
        {
        public:
            BlockSelector(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, bool bmi2, MachineBlock& code) :
                m_Block(block),
                m_Ops(block.Ops),
                m_Instructions(instructions),
                m_Based(based),
                m_BMI2(bmi2),
                m_Code(code)
            {
            }

            std::optional<std::uint32_t> select()
            {
                m_Code.clear();
                m_HintOwn.clear();
                m_PendingMarks.clear();
                m_Code.Homes = AllHomes;
                prepare();
                restart();
                for (m_At = 0; m_At < m_Ops.size(); m_At++)
                {
                    const Op& op = m_Ops[m_At];
                    if (op.Source != m_Source || m_At == 0)
                    {
                        if (!enter(op.Source))
                        {
                            return m_Failed;
                        }
                    }
                    if (m_Instructions[m_Instruction].Native || m_Instructions[m_Instruction].String)
                    {
                        if (bil::info(op.Code).Terminator)
                        {
                            return std::nullopt;
                        }
                        continue;
                    }
                    if (!statement(op))
                    {
                        return m_Failed;
                    }
                    if (bil::info(op.Code).Terminator)
                    {
                        return std::nullopt;
                    }
                }
                return fail(m_Instruction);
            }

        private:
            // Analysis.

            void prepare()
            {
                const std::size_t count = m_Ops.size();
                m_Value.assign(count, Nothing);
                m_Covered.assign(count, false);
                m_Needed.assign(count, false);
                m_Foldable.assign(count, false);
                m_FinalSlot.assign(count, Nothing);
                m_FirstSlot.assign(count, Nothing);
                m_Groups.clear();
                m_GroupAt.assign(count, Nothing);
                m_InsertedInto.assign(count, Nothing);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    const Op& op = m_Ops[i];
                    if (op.Code == Opcode::Insert && op.Immediate == 0 && (op.Auxiliary == 8 || op.Auxiliary == 16) && op.DataType == Type::I32)
                    {
                        m_InsertedInto[op.Operands[1]] = i;
                    }
                }
                // The flags each instruction writes, and the ops that compute them, which
                // RFLAGS holds rather than registers.
                for (std::uint32_t first = 0; first < count;)
                {
                    std::uint32_t end = first;
                    while (end < count && m_Ops[end].Source == m_Ops[first].Source)
                    {
                        end++;
                    }
                    Group group;
                    for (std::uint32_t i = first; i < end; i++)
                    {
                        const Op& op = m_Ops[i];
                        const auto slot = static_cast<std::uint32_t>(op.Immediate);
                        if (op.Code == Opcode::SetState)
                        {
                            if (const std::optional<std::uint32_t> flag = flagOfSlot(slot))
                            {
                                group.Written[*flag] = op.Operands[0];
                                group.Mask |= bitOf(*flag);
                            }
                        }
                    }
                    if (group.Mask != 0)
                    {
                        if (classify(group, first, end))
                        {
                            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                            {
                                if (group.Written[flag] != Nothing)
                                {
                                    cover(group.Written[flag], first);
                                }
                            }
                            // Parity's chain may reach a result truncated from a wider one.
                            if (group.Result != Nothing)
                            {
                                m_Covered[group.Result] = false;
                            }
                        }
                        else
                        {
                            group.Kind = Form::None;
                        }
                        const auto index = static_cast<std::uint32_t>(m_Groups.size());
                        m_Groups.push_back(group);
                        for (std::uint32_t i = first; i < end; i++)
                        {
                            m_GroupAt[i] = index;
                        }
                    }
                    first = end;
                }
                // What is needed in registers: values that statements use, but not the
                // flags RFLAGS holds or the conditions computed from them. A value is hinted
                // at the home of the slot it is the value of where state next goes home.
                std::array<bool, slots::XMM + VectorCount> replaced{};
                for (std::uint32_t i = static_cast<std::uint32_t>(count); i-- > 0;)
                {
                    const Op& op = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(op.Immediate);
                    bool needs = m_Needed[i];
                    if (op.Code == Opcode::Barrier)
                    {
                        for (std::uint32_t named = 0; named < replaced.size(); named++)
                        {
                            replaced[named] = replaced[named] && !bil::namesSlot(op, named);
                        }
                    }
                    if (op.Code == Opcode::SetState && (isRegisterSlot(slot) || isVectorSlot(slot)))
                    {
                        needs = true;
                        if (!replaced[slot] && m_FinalSlot[op.Operands[0]] == Nothing)
                        {
                            m_FinalSlot[op.Operands[0]] = slot;
                        }
                        // Walking back, the last found is the first written.
                        m_FirstSlot[op.Operands[0]] = slot;
                        replaced[slot] = true;
                    }
                    else if (op.Code == Opcode::Store || op.Code == Opcode::Indirect || op.Code == Opcode::CallIndirect || op.Code == Opcode::Return)
                    {
                        needs = true;
                    }
                    if (!needs || m_Covered[i])
                    {
                        continue;
                    }
                    m_Needed[i] = true;
                    const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
                    for (std::uint32_t operand = 0; operand < operandCount; operand++)
                    {
                        // A select's condition is a condition code.
                        if (op.Code == Opcode::Select && operand == 0)
                        {
                            continue;
                        }
                        m_Needed[op.Operands[operand]] = true;
                    }
                }
                // Each value's users, but the flag ops RFLAGS holds.
                m_Users.assign(count, 0);
                m_User.assign(count, Nothing);
                for (std::uint32_t j = 0; j < count; j++)
                {
                    if (m_Covered[j])
                    {
                        continue;
                    }
                    const Op& op = m_Ops[j];
                    const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
                    for (std::uint32_t operand = 0; operand < operandCount; operand++)
                    {
                        m_Users[op.Operands[operand]]++;
                        m_User[op.Operands[operand]] = j;
                    }
                }
                // A load used once, by an op of its own instruction with no access between,
                // is that op's memory operand.
                for (std::uint32_t i = 0; i < count; i++)
                {
                    if (m_Ops[i].Code != Opcode::Load || m_Users[i] != 1 || m_Ops[m_User[i]].Source != m_Ops[i].Source)
                    {
                        continue;
                    }
                    m_Foldable[i] = !accessedBetween(i, m_User[i]);
                }
                // An operation on a load whose result is stored back where it was loaded
                // from, and used nowhere else: one instruction on memory.
                m_StoredInto.assign(count, Nothing);
                m_StoreDone.assign(count, false);
                for (std::uint32_t j = 0; j < count; j++)
                {
                    const Op& store = m_Ops[j];
                    if (store.Code != Opcode::Store)
                    {
                        continue;
                    }
                    const std::uint32_t result = store.Operands[1];
                    const Op& operation = m_Ops[result];
                    if (m_Users[result] != 1 || bil::info(operation.Code).OperandCount == 0 || operation.Source != store.Source)
                    {
                        continue;
                    }
                    const std::uint32_t loaded = rmwLoad(result);
                    if (loaded == Nothing || m_Ops[loaded].Operands[0] != store.Operands[0] || m_Ops[loaded].DataType != operation.DataType || m_Users[loaded] != 1 || accessedBetween(loaded, j))
                    {
                        continue;
                    }
                    m_StoredInto[result] = j;
                }
            }

            // The load an operation works on in memory: its left operand, or for ADC and SBB
            // that of the operation inside.
            std::uint32_t rmwLoad(std::uint32_t result) const
            {
                const Op& operation = m_Ops[result];
                std::uint32_t left = operation.Operands[0];
                if (m_Ops[left].Code == operation.Code && m_Ops[operation.Operands[1]].Code == Opcode::ZeroExtend)
                {
                    left = m_Ops[left].Operands[0];
                }
                return m_Ops[left].Code == Opcode::Load ? left : Nothing;
            }

            // Whether an op after from and before to accesses memory or is a barrier.
            bool accessedBetween(std::uint32_t from, std::uint32_t to) const
            {
                for (std::uint32_t j = from + 1; j < to; j++)
                {
                    const Opcode code = m_Ops[j].Code;
                    if (code == Opcode::Load || code == Opcode::Store || code == Opcode::AtomicRMW || code == Opcode::CmpXchg || code == Opcode::Barrier || code == Opcode::Fence)
                    {
                        return true;
                    }
                }
                return false;
            }

            // Marks flag value and the ops computing it, which the host instruction of its
            // group replaces.
            void cover(std::uint32_t value, std::uint32_t first)
            {
                if (value < first || m_Ops[value].Code == Opcode::Const || m_Covered[value])
                {
                    return;
                }
                const Op& op = m_Ops[value];
                const bool flagShaped = op.DataType == Type::I1 || op.Code == Opcode::PopCount || op.Code == Opcode::Xor || op.Code == Opcode::Truncate;
                if (!flagShaped || op.Code == Opcode::GetState)
                {
                    return;
                }
                m_Covered[value] = true;
                const FlagMatch match = bil::matchFlag(m_Block, value);
                if (match.Idiom == FlagIdiom::Adjust)
                {
                    // extract(xor(xor(left, right), root), 4, 1).
                    const std::uint32_t outer = op.Operands[0];
                    m_Covered[outer] = true;
                    m_Covered[m_Ops[outer].Operands[0]] = true;
                }
                else if (match.Idiom == FlagIdiom::Parity)
                {
                    // not(trunc(popcount(trunc(root, 8)), 1)).
                    std::uint32_t inner = op.Operands[0];
                    while (inner >= first && (m_Ops[inner].Code == Opcode::Truncate || m_Ops[inner].Code == Opcode::PopCount) && m_Ops[inner].DataType != Type::I32)
                    {
                        m_Covered[inner] = true;
                        inner = m_Ops[inner].Operands[0];
                    }
                }
            }

            const Op& opOf(std::uint32_t value) const
            {
                return m_Ops[value];
            }

            bool isConstant(std::uint32_t value, std::uint64_t constant) const
            {
                return bil::isConstant(m_Block, value, constant);
            }

            // Whether value is CF's: where the block starts or at a barrier, or as an
            // instruction writes it.
            bool isCarryValue(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::GetState)
                {
                    return op.Immediate == slots::CF;
                }
                return std::ranges::any_of(m_Ops, [&](const Op& written)
                {
                    return written.Code == Opcode::SetState && written.Immediate == slots::CF && written.Operands[0] == value;
                });
            }

            bool isNoCarry(std::uint32_t carry, std::uint32_t expected) const
            {
                return expected == Nothing ? isConstant(carry, 0) : carry == expected;
            }

            // The host instruction a title instruction's flags come from, by what the lifter
            // wrote them with: Lifter::arithmetic's, increment's and negate's shapes.
            bool classify(Group& group, std::uint32_t first, std::uint32_t end) const
            {
                if (classifyFloatCompare(group))
                {
                    return true;
                }
                const auto matchOf = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing ? FlagMatch{} : bil::matchFlag(m_Block, group.Written[flag]);
                };
                // The result, from ZF, SF, PF or AF.
                std::uint32_t root = Nothing;
                for (const std::uint32_t flag : { Zero, Sign, Parity, Adjust })
                {
                    const FlagMatch match = matchOf(flag);
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    std::uint32_t found = Nothing;
                    if (match.Idiom == FlagIdiom::Zero || match.Idiom == FlagIdiom::Bit || match.Idiom == FlagIdiom::Adjust)
                    {
                        found = match.Root;
                    }
                    else if (match.Idiom == FlagIdiom::Parity)
                    {
                        found = match.Root;
                    }
                    if (found == Nothing)
                    {
                        return false;
                    }
                    if (root == Nothing)
                    {
                        root = found;
                    }
                }
                const FlagMatch carry = matchOf(Carry);
                const FlagMatch overflow = matchOf(Overflow);
                if (root != Nothing)
                {
                    const Op& op = opOf(root);
                    group.Result = root;
                    if (op.Code == Opcode::Add || op.Code == Opcode::Sub)
                    {
                        group.Left = op.Operands[0];
                        group.Right = op.Operands[1];
                        // ADC and SBB: (left op right) op zext(CF).
                        const Op& outer = opOf(op.Operands[1]);
                        if (outer.Code == Opcode::ZeroExtend && isCarryValue(outer.Operands[0]) && opOf(op.Operands[0]).Code == op.Code)
                        {
                            group.CarryIn = outer.Operands[0];
                            group.Left = opOf(op.Operands[0]).Operands[0];
                            group.Right = opOf(op.Operands[0]).Operands[1];
                        }
                        const bool adds = op.Code == Opcode::Add;
                        if (group.CarryIn != Nothing)
                        {
                            group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                        }
                        else if (group.Written[Carry] == Nothing && isConstant(group.Right, 1))
                        {
                            group.Kind = adds ? Form::Increment : Form::Decrement;
                        }
                        else
                        {
                            group.Kind = adds ? Form::Add : Form::Sub;
                        }
                    }
                    else if (op.Code == Opcode::And || op.Code == Opcode::Or || op.Code == Opcode::Xor)
                    {
                        group.Left = op.Operands[0];
                        group.Right = op.Operands[1];
                        constexpr std::pair<Opcode, Form> LogicTable[] = { { Opcode::And, Form::And }, { Opcode::Or, Form::Or }, { Opcode::Xor, Form::Xor } };
                        for (const auto& [code, form] : LogicTable)
                        {
                            if (code == op.Code)
                            {
                                group.Kind = form;
                            }
                        }
                    }
                    else if (op.Code == Opcode::Neg)
                    {
                        group.Left = op.Operands[0];
                        group.Kind = Form::Negate;
                    }
                    else if (op.Code == Opcode::Truncate)
                    {
                        return classifyShift(group, root);
                    }
                    else
                    {
                        return false;
                    }
                }
                else if (carry.Idiom == FlagIdiom::Truncated || overflow.Idiom == FlagIdiom::Truncated)
                {
                    return classifyMultiply(group, carry.Idiom == FlagIdiom::Truncated ? carry : overflow);
                }
                else if (const std::uint32_t rotated = rotateOf(carry, overflow); rotated != Nothing)
                {
                    return classifyRotate(group, rotated);
                }
                else if (const std::uint32_t shifted = shiftIn(first, end); shifted != Nothing)
                {
                    // A shift whose CF or OF alone the passes left.
                    return classifyShift(group, shifted);
                }
                else if (const std::uint32_t operation = loneResult(group, carry, first, end); operation != Nothing)
                {
                    // AND, OR, XOR and NEG whose CF or OF alone the passes left.
                    const Op& op = opOf(operation);
                    group.Result = operation;
                    group.Left = op.Operands[0];
                    group.Right = op.Code == Opcode::Neg ? Nothing : op.Operands[1];
                    constexpr std::pair<Opcode, Form> LoneTable[] = { { Opcode::And, Form::And }, { Opcode::Or, Form::Or }, { Opcode::Xor, Form::Xor }, { Opcode::Neg, Form::Negate } };
                    for (const auto& [code, form] : LoneTable)
                    {
                        if (code == op.Code)
                        {
                            group.Kind = form;
                        }
                    }
                }
                else if (carry.Idiom == FlagIdiom::Carry || overflow.Idiom == FlagIdiom::Overflow)
                {
                    // CMP and SUB whose result nothing reads: CF and OF alone.
                    const FlagMatch& match = carry.Idiom == FlagIdiom::Carry ? carry : overflow;
                    const bool adds = match.Code == Opcode::AddCarry || match.Code == Opcode::AddOverflow;
                    group.Left = match.Left;
                    group.Right = match.Right;
                    if (!isConstant(match.Carry, 0))
                    {
                        group.CarryIn = match.Carry;
                        group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                    }
                    else
                    {
                        group.Kind = adds ? Form::Add : Form::Sub;
                    }
                    group.Result = resultOf(group, adds ? Opcode::Add : Opcode::Sub, first, end);
                }
                else
                {
                    return false;
                }
                if (!isWidth(group.Left))
                {
                    return false;
                }
                const bool adds = group.Kind == Form::Add || group.Kind == Form::AddCarry || group.Kind == Form::Increment;
                const bool subtracts = group.Kind == Form::Sub || group.Kind == Form::SubBorrow || group.Kind == Form::Decrement;
                const Opcode carryCode = adds ? Opcode::AddCarry : Opcode::SubBorrow;
                const Opcode overflowCode = adds ? Opcode::AddOverflow : Opcode::SubOverflow;
                const std::uint32_t width = widthOf(opOf(group.Left).DataType);
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    const FlagMatch match = matchOf(flag);
                    bool matches = false;
                    switch (flag)
                    {
                    case Carry:
                        if (adds || subtracts)
                        {
                            matches = match.Idiom == FlagIdiom::Carry && match.Code == carryCode && match.Left == group.Left && match.Right == group.Right && isNoCarry(match.Carry, group.CarryIn);
                        }
                        else if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::NonZero && match.Root == group.Left;
                        }
                        else
                        {
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        break;
                    case Overflow:
                        if (adds || subtracts)
                        {
                            matches = match.Idiom == FlagIdiom::Overflow && match.Code == overflowCode && match.Left == group.Left && match.Right == group.Right && isNoCarry(match.Carry, group.CarryIn);
                        }
                        else if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::Overflow && match.Code == Opcode::SubOverflow && isConstant(match.Left, 0) && match.Right == group.Left && isConstant(match.Carry, 0);
                        }
                        else
                        {
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        break;
                    case Zero:
                        matches = match.Idiom == FlagIdiom::Zero && match.Root == group.Result;
                        break;
                    case Sign:
                        matches = match.Idiom == FlagIdiom::Bit && match.Root == group.Result && match.Index == width - 1;
                        break;
                    case Parity: {
                        const bool truncated = group.Result != Nothing && opOf(group.Result).Code == Opcode::Truncate && match.Root == opOf(group.Result).Operands[0];
                        matches = match.Idiom == FlagIdiom::Parity && (match.Root == group.Result || truncated);
                        break;
                    }
                    default:
                        if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::Adjust && isConstant(match.Left, 0) && match.Right == group.Left && match.Root == group.Result;
                        }
                        else
                        {
                            matches = (adds || subtracts) && match.Idiom == FlagIdiom::Adjust && match.Left == group.Left && match.Right == group.Right && match.Root == group.Result;
                        }
                        break;
                    }
                    if (!matches)
                    {
                        return false;
                    }
                }
                group.Defined = infoOf(group.Kind).Defined;
                group.Undefined = infoOf(group.Kind).Undefined;
                return true;
            }

            // COMISS and UCOMISS, as Lifter::compareFlags writes them: ZF, PF and CF from
            // comparisons of two singles, unordered setting all three, and the others clear.
            // The passes may have left any of them unwritten.
            bool classifyFloatCompare(Group& group) const
            {
                std::uint32_t left = Nothing;
                std::uint32_t right = Nothing;
                // A comparison code of the two singles, which the first found names.
                const auto compares = [&](std::uint32_t value, Opcode code)
                {
                    const Op& op = opOf(value);
                    if (op.Code != code || opOf(op.Operands[0]).DataType != Type::F32)
                    {
                        return false;
                    }
                    if (left == Nothing)
                    {
                        left = op.Operands[0];
                        right = op.Operands[1];
                    }
                    return op.Operands[0] == left && op.Operands[1] == right;
                };
                const auto orUnordered = [&](std::uint32_t value, Opcode code)
                {
                    const Op& op = opOf(value);
                    if (op.Code != Opcode::Or)
                    {
                        return false;
                    }
                    const bool first = compares(op.Operands[0], code) && compares(op.Operands[1], Opcode::FCmpUnordered);
                    return first || (compares(op.Operands[1], code) && compares(op.Operands[0], Opcode::FCmpUnordered));
                };
                constexpr std::pair<std::uint32_t, Opcode> ComparedTable[] = { { Zero, Opcode::FCmpEqual }, { Carry, Opcode::FCmpLess } };
                bool compared = false;
                for (const auto& [flag, code] : ComparedTable)
                {
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    if (!orUnordered(group.Written[flag], code))
                    {
                        return false;
                    }
                    compared = true;
                }
                if (group.Written[Parity] != Nothing)
                {
                    if (!compares(group.Written[Parity], Opcode::FCmpUnordered))
                    {
                        return false;
                    }
                    compared = true;
                }
                if (!compared)
                {
                    return false;
                }
                for (const std::uint32_t flag : { Overflow, Sign, Adjust })
                {
                    if (group.Written[flag] != Nothing && !isConstant(group.Written[flag], 0))
                    {
                        return false;
                    }
                }
                group.Kind = Form::FloatCompare;
                group.Left = left;
                group.Right = right;
                group.Defined = infoOf(Form::FloatCompare).Defined;
                group.Undefined = 0;
                return true;
            }

            // The op of the instruction at [first, end) that computes what group's CF and OF
            // describe, where one does: its result's other flags are dead.
            std::uint32_t resultOf(const Group& group, Opcode code, std::uint32_t first, std::uint32_t end) const
            {
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Op& op = m_Ops[i];
                    if (op.Code != code)
                    {
                        continue;
                    }
                    if (group.CarryIn == Nothing && op.Operands[0] == group.Left && op.Operands[1] == group.Right)
                    {
                        return i;
                    }
                    if (group.CarryIn != Nothing && opOf(op.Operands[1]).Code == Opcode::ZeroExtend && opOf(op.Operands[1]).Operands[0] == group.CarryIn)
                    {
                        const Op& inner = opOf(op.Operands[0]);
                        if (inner.Code == code && inner.Operands[0] == group.Left && inner.Operands[1] == group.Right)
                        {
                            return i;
                        }
                    }
                }
                return Nothing;
            }

            static bool isRotate(Opcode code)
            {
                return code == Opcode::RotateLeft || code == Opcode::RotateRight;
            }

            bool isBitOf(std::uint32_t value, std::uint32_t root, std::uint32_t index) const
            {
                const FlagMatch match = bil::matchFlag(m_Block, value);
                return match.Idiom == FlagIdiom::Bit && match.Root == root && match.Index == index;
            }

            // Whether flag's written value, where the passes left one, is ZF, SF or PF of
            // root.
            bool isResultFlag(const Group& group, std::uint32_t flag, std::uint32_t root) const
            {
                const std::uint32_t value = group.Written[flag];
                if (value == Nothing)
                {
                    return true;
                }
                const FlagMatch match = bil::matchFlag(m_Block, value);
                const std::uint32_t width = widthOf(opOf(root).DataType);
                switch (flag)
                {
                case Zero:
                    return match.Idiom == FlagIdiom::Zero && match.Root == root;
                case Sign:
                    return match.Idiom == FlagIdiom::Bit && match.Root == root && match.Index == width - 1;
                default: {
                    // Parity is of the low byte, which an 8-bit result truncated from a wider
                    // one shares with it.
                    const Op& result = opOf(root);
                    const bool truncated = result.Code == Opcode::Truncate && result.DataType == Type::I8 && match.Root == result.Operands[0];
                    return match.Idiom == FlagIdiom::Parity && (match.Root == root || truncated);
                }
                }
            }

            // The wide shapes of Lifter::shift and Lifter::multiply: trunc(shl(zext(v),
            // zext(c))), trunc(shr(shr(shl(ext(v), 1), zext(c)), 1)) and trunc(mul(sext(l),
            // sext(r))), shifts by a constant other than zero, where v, l and r are of the
            // result's type: the passes may have made an extension of an extension one.
            std::optional<WideShape> wideShape(std::uint32_t root) const
            {
                const Op& op = opOf(root);
                if (op.Code != Opcode::Truncate || opOf(op.Operands[0]).DataType != Type::I64 || !isWidth(root))
                {
                    return std::nullopt;
                }
                const std::uint32_t width = widthOf(op.DataType);
                const Op& inner = opOf(op.Operands[0]);
                // The value an extension by code extends, where that is of the result's type.
                const auto extendedFrom = [&](std::uint32_t extended, Opcode code)
                {
                    const Op& extension = opOf(extended);
                    return extension.Code == code && opOf(extension.Operands[0]).DataType == op.DataType ? extension.Operands[0] : Nothing;
                };
                // A constant count: extended, or folded into a wide constant.
                const auto constantCount = [&](std::uint32_t counted, WideShape& shape)
                {
                    const Op& extended = opOf(counted);
                    const Op& count = extended.Code == Opcode::ZeroExtend ? opOf(extended.Operands[0]) : extended;
                    if (count.Code != Opcode::Const)
                    {
                        return false;
                    }
                    shape.Count = static_cast<std::uint32_t>(count.Immediate);
                    return shape.Count != 0;
                };
                WideShape shape;
                if (inner.Code == Opcode::Mul)
                {
                    // A constant factor may be folded into a wide constant, whose low half is
                    // the factor as an immediate takes it.
                    const auto factor = [&](std::uint32_t value)
                    {
                        const Op& constant = opOf(value);
                        const auto immediate = static_cast<std::int64_t>(constant.Immediate);
                        const bool fits = constant.Code == Opcode::Const && immediate == static_cast<std::int32_t>(immediate);
                        return fits ? value : extendedFrom(value, Opcode::SignExtend);
                    };
                    shape.Left = extendedFrom(inner.Operands[0], Opcode::SignExtend);
                    shape.Right = factor(inner.Operands[1]);
                    if (width == 8 || shape.Left == Nothing || shape.Right == Nothing)
                    {
                        return std::nullopt;
                    }
                    shape.Kind = Form::Multiply;
                    return shape;
                }
                if (inner.Code == Opcode::ShiftLeft)
                {
                    shape.Left = extendedFrom(inner.Operands[0], Opcode::ZeroExtend);
                    if (shape.Left == Nothing || !constantCount(inner.Operands[1], shape))
                    {
                        return std::nullopt;
                    }
                    shape.Kind = Form::ShiftLeft;
                    return shape;
                }
                if ((inner.Code == Opcode::ShiftRight || inner.Code == Opcode::ShiftRightArithmetic) && isConstant(inner.Operands[1], 1))
                {
                    const bool arithmetic = inner.Code == Opcode::ShiftRightArithmetic;
                    const Op& shift = opOf(inner.Operands[0]);
                    if (shift.Code != inner.Code || !constantCount(shift.Operands[1], shape))
                    {
                        return std::nullopt;
                    }
                    const Op& doubled = opOf(shift.Operands[0]);
                    const Opcode extension = arithmetic ? Opcode::SignExtend : Opcode::ZeroExtend;
                    if (doubled.Code != Opcode::ShiftLeft || !isConstant(doubled.Operands[1], 1))
                    {
                        return std::nullopt;
                    }
                    shape.Left = extendedFrom(doubled.Operands[0], extension);
                    if (shape.Left == Nothing)
                    {
                        return std::nullopt;
                    }
                    shape.Kind = arithmetic ? Form::ShiftRightArithmetic : Form::ShiftRight;
                    shape.Shifted = inner.Operands[0];
                    return shape;
                }
                return std::nullopt;
            }

            // The operation among the ops from first up to end that a group whose CF and OF
            // are all the passes left is of, or Nothing: AND, OR or XOR, where they are clear;
            // NEG, where CF is whether its operand is not zero.
            std::uint32_t loneResult(const Group& group, const FlagMatch& carry, std::uint32_t first, std::uint32_t end) const
            {
                const auto clear = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing || isConstant(group.Written[flag], 0);
                };
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Op& op = opOf(i);
                    const bool logic = op.Code == Opcode::And || op.Code == Opcode::Or || op.Code == Opcode::Xor;
                    if (logic && clear(Carry) && clear(Overflow) && isWidth(i))
                    {
                        return i;
                    }
                    if (op.Code == Opcode::Neg && carry.Idiom == FlagIdiom::NonZero && carry.Root == op.Operands[0] && group.Written[Overflow] == Nothing && isWidth(i))
                    {
                        return i;
                    }
                }
                return Nothing;
            }

            // The result of the shift by a constant among the ops from first up to end, or
            // Nothing.
            std::uint32_t shiftIn(std::uint32_t first, std::uint32_t end) const
            {
                for (std::uint32_t i = first; i < end; i++)
                {
                    if (opOf(i).Code != Opcode::Truncate)
                    {
                        continue;
                    }
                    const std::optional<WideShape> shape = wideShape(i);
                    if (shape && shape->Kind != Form::Multiply)
                    {
                        return i;
                    }
                }
                return Nothing;
            }

            // SHL, SHR and SAR by a constant: ZF, SF and PF of the result; CF the last bit
            // out; OF, defined for a count of one, SF xor CF for SHL, the operand's top bit
            // for SHR, clear for SAR. AF is undefined. The passes may have left any of them
            // unwritten.
            bool classifyShift(Group& group, std::uint32_t root) const
            {
                const std::optional<WideShape> shape = wideShape(root);
                if (!shape || shape->Kind == Form::Multiply)
                {
                    return false;
                }
                const std::uint32_t width = widthOf(opOf(root).DataType);
                if (!isResultFlag(group, Zero, root) || !isResultFlag(group, Sign, root) || !isResultFlag(group, Parity, root) || group.Written[Adjust] != Nothing)
                {
                    return false;
                }
                const bool left = shape->Kind == Form::ShiftLeft;
                const std::uint32_t carry = group.Written[Carry];
                if (carry != Nothing && !isBitOf(carry, left ? opOf(root).Operands[0] : shape->Shifted, left ? width : 0))
                {
                    return false;
                }
                group.Kind = shape->Kind;
                group.Left = shape->Left;
                group.Count = shape->Count;
                group.Result = root;
                group.Defined = bitOf(Carry) | bitOf(Parity) | bitOf(Zero) | bitOf(Sign);
                group.Undefined = bitOf(Adjust);
                if (shape->Count != 1)
                {
                    group.Undefined |= bitOf(Overflow);
                    return true;
                }
                group.Defined |= bitOf(Overflow);
                const std::uint32_t overflow = group.Written[Overflow];
                if (overflow == Nothing)
                {
                    return true;
                }
                const FlagMatch match = bil::matchFlag(m_Block, overflow);
                bool overflows = false;
                if (left)
                {
                    // SF xor CF: the result's top bit and the last bit out.
                    const bool carried = match.Right == carry || isBitOf(match.Right, opOf(root).Operands[0], width);
                    overflows = match.Idiom == FlagIdiom::Difference && carried && isBitOf(match.Left, root, width - 1);
                }
                else if (shape->Kind == Form::ShiftRight)
                {
                    overflows = match.Idiom == FlagIdiom::Bit && match.Root == shape->Left && match.Index == width - 1;
                }
                else
                {
                    overflows = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                }
                return overflows;
            }

            // IMUL with two or three operands: CF and OF where the product does not fit its
            // low half; the others undefined.
            bool classifyMultiply(Group& group, const FlagMatch& carry) const
            {
                const std::optional<WideShape> shape = wideShape(carry.Root);
                const auto written = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing || bil::matchFlag(m_Block, group.Written[flag]).Root == carry.Root;
                };
                if (!shape || shape->Kind != Form::Multiply || opOf(carry.Root).Operands[0] != carry.Wide || !written(Carry) || !written(Overflow))
                {
                    return false;
                }
                for (const std::uint32_t flag : { Parity, Adjust, Zero, Sign })
                {
                    if (group.Written[flag] != Nothing)
                    {
                        return false;
                    }
                }
                group.Kind = Form::Multiply;
                group.Left = shape->Left;
                group.Right = shape->Right;
                group.Result = carry.Root;
                group.Defined = bitOf(Carry) | bitOf(Overflow);
                group.Undefined = bitOf(Parity) | bitOf(Adjust) | bitOf(Zero) | bitOf(Sign);
                return true;
            }

            // The rotate whose flags CF and OF are, from whichever of them the passes left.
            std::uint32_t rotateOf(const FlagMatch& carry, const FlagMatch& overflow) const
            {
                if (carry.Idiom == FlagIdiom::Bit && isRotate(opOf(carry.Root).Code))
                {
                    return carry.Root;
                }
                if (overflow.Idiom == FlagIdiom::Difference)
                {
                    const FlagMatch top = bil::matchFlag(m_Block, overflow.Left);
                    if (top.Idiom == FlagIdiom::Bit && isRotate(opOf(top.Root).Code))
                    {
                        return top.Root;
                    }
                }
                return Nothing;
            }

            // ROL and ROR by a constant: CF is bit 0 of the result for ROL, its top bit for
            // ROR; OF, defined for a count of one, the top bit xor CF for ROL and the top two
            // bits' difference for ROR. They write no other flag; the passes may have left
            // either of CF and OF unwritten.
            bool classifyRotate(Group& group, std::uint32_t root) const
            {
                const Op& op = opOf(root);
                if (!isWidth(root))
                {
                    return false;
                }
                const std::uint32_t width = widthOf(op.DataType);
                const bool left = op.Code == Opcode::RotateLeft;
                std::uint32_t count = op.Operands[1];
                if (opOf(count).Code == Opcode::Truncate)
                {
                    count = opOf(count).Operands[0];
                }
                const Op& countOp = opOf(count);
                if (countOp.Code != Opcode::Const || countOp.Immediate == 0)
                {
                    return false;
                }
                for (const std::uint32_t flag : { Parity, Adjust, Zero, Sign })
                {
                    if (group.Written[flag] != Nothing)
                    {
                        return false;
                    }
                }
                const std::uint32_t carryBit = left ? 0 : width - 1;
                if (group.Written[Carry] != Nothing && !isBitOf(group.Written[Carry], root, carryBit))
                {
                    return false;
                }
                group.Kind = left ? Form::RotateLeft : Form::RotateRight;
                group.Left = op.Operands[0];
                group.Count = static_cast<std::uint32_t>(countOp.Immediate);
                group.Result = root;
                group.Defined = bitOf(Carry);
                if (group.Count != 1)
                {
                    group.Undefined = bitOf(Overflow);
                    return true;
                }
                group.Defined |= bitOf(Overflow);
                if (group.Written[Overflow] == Nothing)
                {
                    return true;
                }
                const FlagMatch overflow = bil::matchFlag(m_Block, group.Written[Overflow]);
                if (overflow.Idiom != FlagIdiom::Difference)
                {
                    return false;
                }
                return left ? isBitOf(overflow.Left, root, width - 1) && isBitOf(overflow.Right, root, carryBit) : isBitOf(overflow.Left, root, carryBit) && isBitOf(overflow.Right, root, width - 2);
            }

            bool isWidth(std::uint32_t value) const
            {
                const Type type = opOf(value).DataType;
                return type == Type::I8 || type == Type::I16 || type == Type::I32;
            }

            // Code.

            std::optional<std::uint32_t> fail(std::uint32_t instruction)
            {
                m_Failed = instruction;
                return instruction;
            }

            bool failed(std::uint32_t instruction)
            {
                m_Failed = instruction;
                return false;
            }

            std::uint32_t newRegister(RegisterClass registerClass, std::uint8_t hint = 0xFF, bool own = true)
            {
                m_Code.Registers.push_back({ registerClass, hint });
                m_HintOwn.push_back(hint != 0xFF && own);
                return static_cast<std::uint32_t>(m_Code.Registers.size() - 1);
            }

            // A general register for value: hinted at the home of the slot whose value it
            // is where state next goes home, which is its own; otherwise at that of the
            // first slot it is written to, as the title keeps it, which a copy it dies at may
            // pass another.
            std::uint32_t hinted(std::uint32_t value)
            {
                const RegisterClass registerClass = value != Nothing && isVectorType(opOf(value).DataType) ? RegisterClass::Vector : RegisterClass::General;
                if (value != Nothing && m_FinalSlot[value] != Nothing)
                {
                    return newRegister(registerClass, homeOf(m_FinalSlot[value]));
                }
                if (value != Nothing && m_FirstSlot[value] != Nothing)
                {
                    return newRegister(registerClass, homeOf(m_FirstSlot[value]), false);
                }
                return newRegister(registerClass);
            }

            MachineInstruction& add(Kind kind)
            {
                MachineInstruction& instruction = m_Code.Code.emplace_back();
                instruction.What = kind;
                instruction.Source = m_Source;
                instruction.Instruction = m_Instruction;
                return instruction;
            }

            void inst(InstId id, std::initializer_list<Operand> operands)
            {
                MachineInstruction& instruction = add(Kind::Instruction);
                instruction.Id = id;
                for (const Operand& operand : operands)
                {
                    instruction.Operands[instruction.Count++] = operand;
                }
            }

            void copy(const Operand& to, const Operand& from)
            {
                MachineInstruction& instruction = add(Kind::Copy);
                instruction.Operands[0] = to;
                instruction.Operands[1] = from;
                instruction.Count = 2;
            }

            // Regions: from the block's start, and from wherever title state was at its
            // homes and may have changed there.

            // Takes the slots seen names from their homes. A flag it does not name stays as
            // RFLAGS held it where that was its slot's value, and may not be read where not.
            void restart(Seen seen = {})
            {
                // With based addresses, R9 is ESP plus the base, which is 4 GB aligned: ESP is
                // its low half, read once the other registers are out of their homes.
                constexpr std::uint32_t OrderTable[RegisterCount] = { slots::EAX, slots::ECX, slots::EDX, slots::EBX, slots::EBP, slots::ESI, slots::EDI, slots::ESP };
                for (const std::uint32_t slot : OrderTable)
                {
                    if ((seen.Registers & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::uint32_t reg = newRegister(RegisterClass::General, HomeTable[slot]);
                    if (slot == slots::ESP && m_Based)
                    {
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), x86::r9d });
                    }
                    else
                    {
                        copy(gpOf(reg, 64), x86::gpq(HomeTable[slot]));
                    }
                    m_Entry[slot] = reg;
                    m_Slot[slot] = AtEntry;
                }
                // XMM registers are taken from their homes where they are first read.
                for (std::uint32_t vector = 0; vector < VectorCount; vector++)
                {
                    if ((seen.Vectors & (1u << vector)) != 0)
                    {
                        m_VectorEntry[vector] = Nothing;
                        m_VectorSlot[vector] = AtEntry;
                    }
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((seen.Flags & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = {};
                        m_FlagSlot[flag] = AtEntry;
                    }
                    else if (!holdsCurrent(flag))
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Op = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // Title state to its homes, of the slots seen names: the registers by copies,
            // the flags as RFLAGS must already hold them.
            bool home(Seen seen = {})
            {
                markPending();
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((seen.Flags & bitOf(flag)) != 0 && !holdsCurrent(flag))
                    {
                        return failed(m_Held[flag].Instruction != Nothing ? m_Held[flag].Instruction : m_Instruction);
                    }
                }
                // Every value first, then the copies: values computed only now read
                // registers the copies may write.
                std::array<std::uint32_t, RegisterCount> regs{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((seen.Registers & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    regs[slot] = *reg;
                }
                // XMM registers never taken from their homes are still there.
                std::array<std::uint32_t, VectorCount> vectors{};
                vectors.fill(Nothing);
                for (std::uint32_t vector = 0; vector < VectorCount; vector++)
                {
                    if ((seen.Vectors & (1u << vector)) == 0 || (m_VectorSlot[vector] == AtEntry && m_VectorEntry[vector] == Nothing))
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slots::XMM + vector);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    vectors[vector] = *reg;
                }
                for (std::uint32_t vector = 0; vector < VectorCount; vector++)
                {
                    if (vectors[vector] != Nothing)
                    {
                        copy(x86::xmm(vector), vecOf(vectors[vector]));
                    }
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((seen.Registers & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::uint32_t reg = regs[slot];
                    if (slot == slots::ESP && m_Based)
                    {
                        MachineInstruction& instruction = add(Kind::Instruction);
                        instruction.Id = x86::Inst::kIdLea;
                        instruction.Operands[0] = x86::r9;
                        instruction.Operands[1] = x86::ptr(x86::r12, gpOf(reg, 64));
                        instruction.Count = 2;
                    }
                    else
                    {
                        copy(x86::gpq(HomeTable[slot]), gpOf(reg, 64));
                    }
                }
                return true;
            }

            // The register of the slot's value, computed where it was put off.
            std::optional<std::uint32_t> slotRegister(std::uint32_t slot)
            {
                if (isVectorSlot(slot))
                {
                    const std::uint32_t vector = slot - slots::XMM;
                    if (m_VectorSlot[vector] != AtEntry)
                    {
                        return compute(m_VectorSlot[vector]);
                    }
                    if (m_VectorEntry[vector] == Nothing)
                    {
                        m_VectorEntry[vector] = newRegister(RegisterClass::Vector, homeOf(slot));
                        copy(vecOf(m_VectorEntry[vector]), x86::xmm(vector));
                    }
                    return m_VectorEntry[vector];
                }
                return m_Slot[slot] == AtEntry ? m_Entry[slot] : compute(m_Slot[slot]);
            }

            // Whether RFLAGS holds the value the flag's slot has now.
            bool holdsCurrent(std::uint32_t flag) const
            {
                const Held& held = m_Held[flag];
                const std::uint32_t current = m_FlagSlot[flag];
                switch (held.What)
                {
                case Held::Kind::Entry:
                    return current == AtEntry;
                case Held::Kind::Value:
                    return current == held.Op;
                case Held::Kind::Undefined:
                    return current == held.Op || (current != AtEntry && opOf(current).Source == m_Instructions[held.Instruction].Source);
                default:
                    return false;
                }
            }

            // Whether RFLAGS holds value for flag.
            bool holds(std::uint32_t flag, std::uint32_t value) const
            {
                const Held& held = m_Held[flag];
                const Op& op = opOf(value);
                if (op.Code == Opcode::GetState && op.Immediate == FlagSlotTable[flag])
                {
                    return held.What == Held::Kind::Entry;
                }
                return held.What == Held::Kind::Value && held.Op == value;
            }

            // Enters the title instruction at source.
            bool enter(Address source)
            {
                m_Source = source;
                const auto first = m_Instruction;
                std::uint32_t index = m_At == 0 ? 0 : m_Instruction + 1;
                while (index < m_Instructions.size() && m_Instructions[index].Source != source)
                {
                    // An instruction the passes left no ops of.
                    m_Instruction = index;
                    add(Kind::Begin);
                    index++;
                }
                if (index == m_Instructions.size())
                {
                    return failed(first);
                }
                m_Instruction = index;
                const BlockInstruction& instruction = m_Instructions[index];
                // What its code reads, and reads or writes, of title state: all of it at a
                // hook or watch, and for one run as it is or by the host, what its barriers
                // name, the one before its ops and the one after.
                std::uint64_t read = bil::AllSlots;
                std::uint64_t written = bil::AllSlots;
                // Whether its ops end the block: where it runs natively, its own code does.
                bool ends = false;
                {
                    std::uint32_t last = m_At;
                    while (last + 1 < m_Ops.size() && m_Ops[last + 1].Source == source)
                    {
                        last++;
                    }
                    ends = bil::info(m_Ops[last].Code).Terminator;
                    if (!instruction.Barrier && m_Ops[m_At].Code == Opcode::Barrier && m_Ops[last].Code == Opcode::Barrier && last != m_At)
                    {
                        read = m_Ops[m_At].Immediate;
                        written = m_Ops[last].Immediate;
                    }
                }
                if (instruction.String)
                {
                    if (instruction.Barrier)
                    {
                        if (!home())
                        {
                            return false;
                        }
                        MachineInstruction& begin = add(Kind::Begin);
                        begin.Reads = AllHomes;
                        begin.Writes = ~RegisterMask{ 0 };
                        restart();
                    }
                    else
                    {
                        add(Kind::Begin);
                    }
                    return string();
                }
                if (instruction.Barrier || instruction.Native)
                {
                    if (!home(seenOf(read)))
                    {
                        return false;
                    }
                    MachineInstruction& begin = add(Kind::Begin);
                    if (instruction.Barrier)
                    {
                        begin.Reads = AllHomes;
                        begin.Writes = ~RegisterMask{ 0 };
                    }
                    if (instruction.Native)
                    {
                        MachineInstruction& native = add(Kind::Native);
                        native.Reads = homesOf(seenOf(read).Registers) | vectorHomesOf(seenOf(read).Vectors);
                        native.Writes = written == bil::AllSlots ? ~RegisterMask{ 0 } : homesOf(seenOf(written).Registers) | vectorHomesOf(seenOf(written).Vectors) | NativeScratch;
                        if (ends)
                        {
                            return true;
                        }
                    }
                    restart(seenOf(written));
                    return true;
                }
                add(Kind::Begin);
                return true;
            }

            // Statements.

            bool statement(const Op& op)
            {
                const auto slot = static_cast<std::uint32_t>(op.Immediate);
                switch (op.Code)
                {
                case Opcode::GetState:
                    if (isRegisterSlot(slot) || isVectorSlot(slot))
                    {
                        const std::optional<std::uint32_t> reg = slotRegister(slot);
                        if (!reg)
                        {
                            return failed(m_Instruction);
                        }
                        m_Value[m_At] = *reg;
                        return true;
                    }
                    // MXCSR's rounding control, which CVTSS2SI follows as the title's.
                    return flagOfSlot(slot).has_value() || slot == slots::MXCSR || failed(m_Instruction);
                case Opcode::SetState:
                    return setState(slot, op.Operands[0]);
                case Opcode::Load:
                    if (m_Foldable[m_At] || !m_Needed[m_At])
                    {
                        return true;
                    }
                    return compute(m_At).has_value() || failed(m_Instruction);
                case Opcode::Store:
                    return store(op);
                case Opcode::Barrier:
                    // Those of the instruction's start, which entering it handled.
                    return true;
                case Opcode::DivUnsigned:
                case Opcode::DivSigned:
                    return divide();
                case Opcode::FaultIf:
                    // A division's, whose host instruction faults itself.
                    return true;
                default:
                    if (bil::info(op.Code).Terminator)
                    {
                        return end(op);
                    }
                    // Pure ops are computed where they are used.
                    return true;
                }
            }

            // DIV and IDIV, of the instruction at m_At's division, as the host's, with title
            // state at its homes as a #DE sees it. The flags are undefined, the title's kept.
            bool divide()
            {
                std::uint32_t first = m_At;
                while (first > 0 && m_Ops[first - 1].Source == m_Source)
                {
                    first--;
                }
                std::uint32_t end = m_At;
                while (end < m_Ops.size() && m_Ops[end].Source == m_Source)
                {
                    end++;
                }
                const std::optional<Division> division = divisionIn(m_Block, first, end);
                if (!division || !home())
                {
                    return failed(m_Instruction);
                }
                const std::optional<std::uint32_t> high = compute(division->High);
                const std::optional<std::uint32_t> low = compute(division->Low);
                const std::optional<Operand> divisor = operandOf(division->Divisor, 32, false, true);
                if (!high || !low || !divisor)
                {
                    return failed(m_Instruction);
                }
                copy(x86::rdx, gpOf(*high, 64));
                copy(x86::rax, gpOf(*low, 64));
                inst(division->Signed ? x86::Inst::kIdIdiv : x86::Inst::kIdDiv, { x86::edx, x86::eax, *divisor });
                // The quotient's and remainder's low halves, as the instruction's ops take them.
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Op& op = m_Ops[i];
                    if (op.Code != Opcode::Truncate || op.DataType != Type::I32 || (op.Operands[0] != division->Quotient && op.Operands[0] != division->Remainder))
                    {
                        continue;
                    }
                    const bool quotient = op.Operands[0] == division->Quotient;
                    const std::uint32_t reg = newRegister(RegisterClass::General, quotient ? 0 : 2);
                    copy(gpOf(reg, 64), quotient ? x86::rax : x86::rdx);
                    m_Value[i] = reg;
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    m_Held[flag] = { .What = Held::Kind::Undefined, .Op = m_FlagSlot[flag], .Instruction = m_Instruction };
                }
                return true;
            }

            // The ops of the instruction at m_At: from first up to end.
            std::pair<std::uint32_t, std::uint32_t> rangeAt() const
            {
                std::uint32_t first = m_At;
                while (first > 0 && m_Ops[first - 1].Source == m_Source)
                {
                    first--;
                }
                std::uint32_t end = m_At;
                while (end < m_Ops.size() && m_Ops[end].Source == m_Source)
                {
                    end++;
                }
                return { first, end };
            }

            // The value the instruction's ops set slot to, or Nothing where the passes left
            // no setstate of it.
            std::uint32_t settingOf(std::uint32_t slot, std::uint32_t first, std::uint32_t end) const
            {
                std::uint32_t value = Nothing;
                for (std::uint32_t i = first; i < end; i++)
                {
                    if (m_Ops[i].Code == Opcode::SetState && m_Ops[i].Immediate == slot)
                    {
                        value = m_Ops[i].Operands[0];
                    }
                }
                return value;
            }

            // Slot becomes reg, which holds what the instruction set it to, where its ops
            // set it.
            bool setFrom(std::uint32_t slot, std::uint32_t reg, std::uint32_t first, std::uint32_t end)
            {
                const std::uint32_t value = settingOf(slot, first, end);
                if (value == Nothing)
                {
                    return true;
                }
                if (m_Value[value] == Nothing && value >= first)
                {
                    m_Value[value] = reg;
                }
                return setState(slot, value);
            }

            // Whether value is slot's now, as the instruction at m_At starts: its current
            // value, or the passes forwarded a read of it from before.
            bool current(std::uint32_t value, std::uint32_t slot) const
            {
                const Op& op = opOf(value);
                const bool read = op.Code == Opcode::GetState && op.Immediate == slot;
                if (isRegisterSlot(slot))
                {
                    return m_Slot[slot] == value || (m_Slot[slot] == AtEntry && read);
                }
                return slot == slots::DF && read;
            }

            // The string instruction at m_At, from what its ops do, as lift::matchString
            // finds it, as the host's own: through ESI, EDI and ECX in their homes, with based
            // addressing plus the base, and a repeated one in one instruction rather than a
            // pass per element. DF is RFLAGS', as setState keeps it. The values its ops leave
            // to the code after it are the registers it leaves them in, or it fails.
            bool string()
            {
                const auto [first, end] = rangeAt();
                const lift::EntryTest entry = [this](std::uint32_t value, std::uint32_t slot)
                {
                    return current(value, slot);
                };
                const std::optional<lift::StringMatch> match = lift::matchString(m_Block, first, end, m_Instructions[m_Instruction].Next, entry);
                if (!match)
                {
                    return failed(m_Instruction);
                }
                const StringForm& form = stringFormOf(match->Operation);
                const bool repeated = match->Repeat != lift::StringRepeat::None;
                const bool stores = match->Operation == lift::StringOperation::Move || match->Operation == lift::StringOperation::Store;
                const bool loads = match->Operation == lift::StringOperation::Load;
                const bool compares = match->Operation == lift::StringOperation::Compare || match->Operation == lift::StringOperation::Scan;
                const auto size = static_cast<std::uint32_t>(match->Size);
                std::uint8_t reads = 0;
                std::uint8_t writes = 0;
                std::array<Operand, 2> operands{};
                for (std::uint32_t i = 0; i < 2; i++)
                {
                    const StringOperand which = i == 0 ? form.First : form.Second;
                    if (which == StringOperand::Accumulator)
                    {
                        operands[i] = AccumulatorRegister[std::countr_zero(size)];
                        (loads ? writes : reads) |= static_cast<std::uint8_t>(1u << slots::EAX);
                        continue;
                    }
                    const std::uint32_t slot = which == StringOperand::Source ? slots::ESI : slots::EDI;
                    const x86::Gp home = x86::gpq(HomeTable[slot]);
                    operands[i] = x86::ptr(m_Based ? home : home.r32(), 0, size);
                    reads |= static_cast<std::uint8_t>(1u << slot);
                    writes |= static_cast<std::uint8_t>(1u << slot);
                }
                if (repeated)
                {
                    reads |= static_cast<std::uint8_t>(1u << slots::ECX);
                    writes |= static_cast<std::uint8_t>(1u << slots::ECX);
                }
                // Its ops' reads of registers, which the passes may have forwarded to later
                // ops: the values the registers have as it starts.
                std::uint8_t set = 0;
                for (std::uint32_t i = first; i < end; i++)
                {
                    const Op& op = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(op.Immediate);
                    if (op.Code == Opcode::SetState && isRegisterSlot(slot))
                    {
                        set |= static_cast<std::uint8_t>(1u << slot);
                    }
                    if (op.Code != Opcode::GetState || !isRegisterSlot(slot) || (set & (1u << slot)) != 0)
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    m_Value[i] = *reg;
                }
                // Title registers in their homes: every value first, then the copies.
                std::array<std::uint32_t, RegisterCount> homed{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((reads & (1u << slot)) == 0)
                    {
                        continue;
                    }
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    homed[slot] = *reg;
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((reads & (1u << slot)) != 0)
                    {
                        copy(x86::gpq(HomeTable[slot]), gpOf(homed[slot], 64));
                    }
                }
                const bool ranged = stores && repeated;
                if (ranged)
                {
                    inst(x86::Inst::kIdMov, { x86::r11d, x86::edi });
                }
                const auto rebase = [&](bool on)
                {
                    for (const std::uint32_t slot : { slots::ESI, slots::EDI })
                    {
                        if (!m_Based || (reads & (1u << slot)) == 0)
                        {
                            continue;
                        }
                        const x86::Gp home = x86::gpq(HomeTable[slot]);
                        // The base's low half is zero, so the low half is the title's address.
                        if (on)
                        {
                            inst(x86::Inst::kIdLea, { home, x86::ptr(home, x86::r12) });
                        }
                        else
                        {
                            inst(x86::Inst::kIdMov, { home.r32(), home.r32() });
                        }
                    }
                };
                rebase(true);
                MachineInstruction& instruction = add(Kind::Instruction);
                instruction.Id = form.Id;
                if (match->Repeat == lift::StringRepeat::WhileNotEqual)
                {
                    instruction.Options = InstOptions::kX86_Repne;
                }
                else if (repeated)
                {
                    instruction.Options = InstOptions::kX86_Rep;
                }
                instruction.Count = 2;
                std::copy_n(operands.begin(), 2, instruction.Operands.begin());
                instruction.Reads = homesOf(reads);
                instruction.Writes = homesOf(writes);
                rebase(false);
                if (ranged)
                {
                    MachineInstruction& mark = add(Kind::MarkRange);
                    mark.Operands[0] = x86::edi;
                    mark.Count = 1;
                    mark.Immediate = size;
                    mark.Reads = maskOf(x86::r11) | maskOf(x86::rdi);
                    mark.Writes = maskOf(x86::r11) | maskOf(x86::r13) | maskOf(x86::r14);
                }
                else if (stores)
                {
                    pendMarks({ .Base = homed[slots::EDI] }, size);
                }
                // What it wrote, as the values its ops set: every copy first.
                std::array<std::uint32_t, RegisterCount> out{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((writes & (1u << slot)) != 0)
                    {
                        out[slot] = newRegister(RegisterClass::General, HomeTable[slot], false);
                        copy(gpOf(out[slot], 64), x86::gpq(HomeTable[slot]));
                    }
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    if ((writes & (1u << slot)) != 0 && !setFrom(slot, out[slot], first, end))
                    {
                        return false;
                    }
                }
                // The element LODS loaded is the accumulator's low bits.
                for (std::uint32_t i = first; i < end && loads; i++)
                {
                    if (m_Ops[i].Code == Opcode::Load && m_Value[i] == Nothing)
                    {
                        m_Value[i] = out[slots::EAX];
                    }
                }
                // CMPS and SCAS leave the flags of the comparison in RFLAGS.
                for (std::uint32_t flag = 0; flag < FlagCount && compares; flag++)
                {
                    const std::uint32_t value = settingOf(FlagSlotTable[flag], first, end);
                    if (value == Nothing)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Op = Nothing, .Instruction = m_Instruction };
                        continue;
                    }
                    m_Held[flag] = { .What = Held::Kind::Value, .Op = value, .Instruction = m_Instruction };
                    m_FlagSlot[flag] = value;
                }
                // Any other value of its ops the code after reads, the host's instruction
                // does not leave anywhere.
                for (std::uint32_t i = end; i < m_Ops.size(); i++)
                {
                    const Op& op = m_Ops[i];
                    for (std::uint32_t k = 0; k < bil::info(op.Code).OperandCount; k++)
                    {
                        const std::uint32_t used = op.Operands[k];
                        if (used < first || used >= end || m_Value[used] != Nothing)
                        {
                            continue;
                        }
                        const bool flag = compares && std::ranges::any_of(FlagSlotTable, [&](std::uint32_t slot)
                        {
                            return settingOf(slot, first, end) == used;
                        });
                        if (!flag)
                        {
                            return failed(m_Instruction);
                        }
                    }
                }
                // Where its ops end the block, as a repeated one's loop does or where the
                // instructions ran out, the host's goes on after it.
                if (bil::info(m_Ops[end - 1].Code).Terminator)
                {
                    if (!home())
                    {
                        return false;
                    }
                    MachineInstruction& jump = add(Kind::Jump);
                    jump.Reads = AllHomes;
                    jump.Target = m_Instructions[m_Instruction].Next;
                }
                return true;
            }

            bool setState(std::uint32_t slot, std::uint32_t value)
            {
                if (isVectorSlot(slot))
                {
                    if (!compute(value))
                    {
                        return failed(m_Instruction);
                    }
                    m_VectorSlot[slot - slots::XMM] = value;
                    return true;
                }
                if (isRegisterSlot(slot))
                {
                    // Address arithmetic waits until it is read or goes home: LEA, which
                    // computes it then, leaves the flags alone, and its parts may fold
                    // into the addresses that read it meanwhile.
                    if (!deferrable(value) && !compute(value))
                    {
                        return failed(m_Instruction);
                    }
                    // Marks through the slot's old value are made now, as the title's
                    // register changes, so that it need not outlive it.
                    const std::uint32_t old = m_Slot[slot] == AtEntry ? m_Entry[slot] : m_Value[m_Slot[slot]];
                    if (old != Nothing)
                    {
                        markThrough(old);
                    }
                    m_Slot[slot] = value;
                    return true;
                }
                // DF is RFLAGS', as the host's string instructions read it.
                if (slot == slots::DF && opOf(value).Code == Opcode::Const)
                {
                    inst(opOf(value).Immediate != 0 ? x86::Inst::kIdStd : x86::Inst::kIdCld, {});
                    return true;
                }
                const std::optional<std::uint32_t> flag = flagOfSlot(slot);
                if (!flag)
                {
                    return failed(m_Instruction);
                }
                const std::uint32_t at = m_GroupAt[m_At];
                if (at == Nothing || m_Groups[at].Kind == Form::None || m_Groups[at].Written[*flag] != value)
                {
                    return failed(m_Instruction);
                }
                if (!m_Groups[at].Emitted && !emitGroup(m_Groups[at]))
                {
                    return false;
                }
                m_FlagSlot[*flag] = value;
                return true;
            }

            bool store(const Op& op)
            {
                if (m_StoreDone[m_At])
                {
                    return true;
                }
                const std::uint32_t value = op.Operands[1];
                if (const std::optional<bool> stored = storeVector(op))
                {
                    return *stored || failed(m_Instruction);
                }
                const std::uint32_t width = widthOf(opOf(value).DataType);
                if (width > 32)
                {
                    return failed(m_Instruction);
                }
                std::optional<Operand> source;
                if (opOf(value).Code == Opcode::Const)
                {
                    source = Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(opOf(value).Immediate)));
                }
                else
                {
                    const std::optional<std::uint32_t> reg = compute(value);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    // Its operation, done on memory.
                    if (m_StoreDone[m_At])
                    {
                        return true;
                    }
                    source = gpOf(*reg, width);
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(op.Operands[0], width / 8, form);
                if (!memory)
                {
                    return failed(m_Instruction);
                }
                inst(x86::Inst::kIdMov, { *memory, *source });
                if (!form.Stack)
                {
                    pendMarks(form, width / 8);
                }
                return true;
            }

            // A store of what XMM registers hold: a vector, a single, or a vector's low or
            // high quadword (MOVLPS and MOVHPS). Whether it was stored, or nothing where it
            // is not such a store.
            std::optional<bool> storeVector(const Op& op)
            {
                const std::uint32_t value = op.Operands[1];
                const Op& stored = opOf(value);
                InstId id = x86::Inst::kIdNone;
                std::uint32_t source = value;
                std::uint32_t size = 0;
                if (stored.DataType == Type::V128)
                {
                    id = x86::Inst::kIdMovups;
                    size = 16;
                }
                else if (stored.DataType == Type::F32)
                {
                    id = x86::Inst::kIdMovss;
                    size = 4;
                }
                else if (stored.DataType == Type::I64 && stored.Code == Opcode::ExtractLane && static_cast<bil::LaneFormat>(stored.Auxiliary) == bil::LaneFormat::I64x2 && opOf(stored.Operands[0]).DataType == Type::V128)
                {
                    id = stored.Immediate == 0 ? x86::Inst::kIdMovlps : x86::Inst::kIdMovhps;
                    source = stored.Operands[0];
                    size = 8;
                }
                else
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> reg = compute(source);
                if (!reg)
                {
                    return false;
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(op.Operands[0], size, form);
                if (!memory)
                {
                    return false;
                }
                inst(id, { *memory, vecOf(*reg) });
                if (!form.Stack)
                {
                    pendMarks(form, size);
                }
                return true;
            }

            // A store's marks, shared with the other stores through the same base and index
            // that lie within a page's length of it: the pages of the lowest one's first byte
            // and the highest one's last are then exactly the pages they wrote. Registers do
            // not change, so marking them all at once, before the block's state can be seen,
            // marks the same pages.
            void pendMarks(const AddressForm& form, std::uint32_t size)
            {
                const std::int64_t first = static_cast<std::int32_t>(form.Displacement);
                const std::int64_t end = first + size;
                const auto same = std::ranges::find_if(m_PendingMarks, [&](const PendingMarks& pending)
                {
                    return pending.Base == form.Base && pending.Index == form.Index && pending.Shift == form.Shift;
                });
                if (same != m_PendingMarks.end())
                {
                    const std::int64_t lowest = std::min(same->First, first);
                    const std::int64_t highest = std::max(same->End, end);
                    if (highest - lowest <= PageSize && lowest >= INT32_MIN && lowest <= INT32_MAX)
                    {
                        same->First = lowest;
                        same->End = highest;
                        return;
                    }
                    markPages(*same);
                    m_PendingMarks.erase(same);
                }
                m_PendingMarks.push_back({ .Base = form.Base, .Index = form.Index, .Shift = form.Shift, .First = first, .End = end });
            }

            void markPages(const PendingMarks& pending)
            {
                const AddressForm form{ .Base = pending.Base, .Index = pending.Index, .Shift = pending.Shift, .Displacement = static_cast<std::uint32_t>(pending.First) };
                const auto size = static_cast<std::uint64_t>(pending.End - pending.First);
                MachineInstruction& prepare = add(Kind::PreparePages);
                prepare.Operands[0] = titleAddress(form);
                prepare.Count = 1;
                prepare.Immediate = size;
                prepare.Writes = maskOf(x86::r8) | maskOf(x86::r11);
                MachineInstruction& mark = add(Kind::MarkPages);
                mark.Immediate = size;
                mark.Reads = maskOf(x86::r8) | maskOf(x86::r11);
            }

            void markThrough(std::uint32_t reg)
            {
                std::erase_if(m_PendingMarks, [&](const PendingMarks& pending)
                {
                    const bool through = pending.Base == reg || pending.Index == reg;
                    if (through)
                    {
                        markPages(pending);
                    }
                    return through;
                });
            }

            void markPending()
            {
                for (const PendingMarks& pending : m_PendingMarks)
                {
                    markPages(pending);
                }
                m_PendingMarks.clear();
            }

            // The ways out.
            bool end(const Op& op)
            {
                std::optional<x86::CondCode> condition;
                if (op.Code == Opcode::Branch)
                {
                    condition = conditionOf(op.Operands[0]);
                    if (!condition)
                    {
                        return failed(m_Instruction);
                    }
                }
                const bool targetsValue = op.Code == Opcode::Indirect || op.Code == Opcode::CallIndirect || op.Code == Opcode::Return;
                std::optional<std::uint32_t> target;
                if (targetsValue)
                {
                    target = compute(op.Operands[0]);
                    if (!target)
                    {
                        return failed(m_Instruction);
                    }
                }
                if (!home())
                {
                    return false;
                }
                if (target)
                {
                    copy(x86::r14, gpOf(*target, 64));
                }
                constexpr std::pair<Opcode, Kind> EndingTable[] = {
                    { Opcode::Jump, Kind::Jump },
                    { Opcode::Branch, Kind::Branch },
                    { Opcode::Exit, Kind::Exit },
                    { Opcode::Indirect, Kind::Indirect },
                    { Opcode::Call, Kind::Call },
                    { Opcode::CallIndirect, Kind::Call },
                    { Opcode::Return, Kind::Return },
                    { Opcode::Stop, Kind::Stop },
                };
                Kind kind = Kind::Stop;
                for (const auto& [code, ending] : EndingTable)
                {
                    if (code == op.Code)
                    {
                        kind = ending;
                    }
                }
                MachineInstruction& ending = add(kind);
                ending.Reads = AllHomes | (target ? maskOf(x86::r14) : 0);
                ending.Target = static_cast<Address>(op.Immediate);
                ending.Other = op.Auxiliary;
                ending.Immediate = op.Immediate;
                ending.HasTarget = op.Code != Opcode::CallIndirect;
                if (condition)
                {
                    ending.Condition = *condition;
                }
                return true;
            }

            // Conditions, of the flags RFLAGS holds.
            std::optional<x86::CondCode> conditionOf(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                const auto flagOf = [&](std::uint32_t operand) -> std::uint32_t
                {
                    for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                    {
                        if (FlagConditionTable[flag] && holds(flag, operand))
                        {
                            return flag;
                        }
                    }
                    return Nothing;
                };
                if (const std::uint32_t flag = flagOf(value); flag != Nothing)
                {
                    return FlagConditionTable[flag];
                }
                if (op.Code == Opcode::Not)
                {
                    const std::optional<x86::CondCode> inner = conditionOf(op.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    return x86::negate_cond(*inner);
                }
                const std::uint32_t a = op.Code == Opcode::Xor || op.Code == Opcode::Or ? flagOf(op.Operands[0]) : Nothing;
                const std::uint32_t b = op.Code == Opcode::Xor || op.Code == Opcode::Or ? flagOf(op.Operands[1]) : Nothing;
                if (op.Code == Opcode::Xor && ((a == Sign && b == Overflow) || (a == Overflow && b == Sign)))
                {
                    return x86::CondCode::kL;
                }
                if (op.Code == Opcode::Or)
                {
                    if ((a == Carry && b == Zero) || (a == Zero && b == Carry))
                    {
                        return x86::CondCode::kBE;
                    }
                    if (a == Zero && conditionOf(op.Operands[1]) == x86::CondCode::kL)
                    {
                        return x86::CondCode::kLE;
                    }
                }
                return std::nullopt;
            }

            // Values.

            // The virtual register value is computed into, once.
            std::optional<std::uint32_t> compute(std::uint32_t value)
            {
                if (m_Value[value] != Nothing)
                {
                    return m_Value[value];
                }
                const Op& op = opOf(value);
                if (isVectorType(op.DataType))
                {
                    return computeVector(value);
                }
                const std::uint32_t groupAt = m_GroupAt[value];
                if (groupAt != Nothing && m_Groups[groupAt].Kind != Form::None && m_Groups[groupAt].Result == value && !m_Groups[groupAt].Emitted)
                {
                    if (!emitGroup(m_Groups[groupAt]) || m_Value[value] == Nothing)
                    {
                        return std::nullopt;
                    }
                    return m_Value[value];
                }
                const std::uint32_t width = widthOf(op.DataType);
                if (width > 32 || m_Covered[value])
                {
                    return std::nullopt;
                }
                const auto fresh = [&]
                {
                    return hinted(value);
                };
                std::uint32_t reg = Nothing;
                switch (op.Code)
                {
                case Opcode::Const:
                    reg = fresh();
                    inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(static_cast<std::uint32_t>(op.Immediate))) });
                    break;
                case Opcode::Load: {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(op.Operands[0], width / 8, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(width == 32 ? x86::Inst::kIdMov : x86::Inst::kIdMovzx, { gpOf(reg, 32), *memory });
                    break;
                }
                case Opcode::Add:
                case Opcode::Sub: {
                    if (const std::optional<std::uint32_t> carried = withCarry(value))
                    {
                        return carried;
                    }
                    // LEA, which leaves the flags alone, where it can compute it.
                    if (width == 32)
                    {
                        AddressForm form;
                        if (splittable(value) && split(value, form))
                        {
                            reg = fresh();
                            inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                            break;
                        }
                    }
                    return clobbering(value);
                }
                case Opcode::And:
                case Opcode::Or:
                case Opcode::Xor:
                case Opcode::Neg:
                    return clobbering(value);
                case Opcode::Not: {
                    const std::optional<std::uint32_t> source = compute(op.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*source, 64));
                    inst(x86::Inst::kIdNot, { gpOf(reg, width) });
                    break;
                }
                case Opcode::RotateLeft:
                case Opcode::RotateRight:
                    return wide(value);
                case Opcode::ShiftLeft:
                case Opcode::ShiftRight:
                case Opcode::ShiftRightArithmetic: {
                    if (scaleOf(value))
                    {
                        AddressForm form;
                        if (address(value, form))
                        {
                            reg = fresh();
                            inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                            break;
                        }
                    }
                    if (opOf(op.Operands[1]).Code != Opcode::Const || opOf(op.Operands[1]).Immediate >= width)
                    {
                        return std::nullopt;
                    }
                    constexpr std::pair<Opcode, InstId> ShiftTable[] = {
                        { Opcode::ShiftLeft, x86::Inst::kIdShl },
                        { Opcode::ShiftRight, x86::Inst::kIdShr },
                        { Opcode::ShiftRightArithmetic, x86::Inst::kIdSar },
                    };
                    InstId id = x86::Inst::kIdNone;
                    for (const auto& [code, form] : ShiftTable)
                    {
                        if (code == op.Code)
                        {
                            id = form;
                        }
                    }
                    const std::optional<std::uint32_t> shifted = twoAddress(id, value, op.Operands[0], Nothing, width, Imm(static_cast<std::int64_t>(opOf(op.Operands[1]).Immediate)));
                    garble(AllFlags);
                    return shifted;
                }
                case Opcode::Truncate:
                case Opcode::Extract: {
                    if (op.Code == Opcode::Extract && op.Immediate != 0)
                    {
                        return extractHigh(value);
                    }
                    if (opOf(op.Operands[0]).DataType == Type::I64)
                    {
                        return wide(value);
                    }
                    if (op.Code == Opcode::Extract && op.Auxiliary != width && op.Auxiliary != 8 && op.Auxiliary != 16)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> source = compute(op.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    if (op.Code == Opcode::Truncate || op.Auxiliary == width)
                    {
                        // The low bits of the register the value is in.
                        reg = *source;
                        break;
                    }
                    reg = fresh();
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(*source, op.Auxiliary) });
                    break;
                }
                case Opcode::ZeroExtend:
                case Opcode::SignExtend: {
                    const Op& source = opOf(op.Operands[0]);
                    const std::uint32_t from = widthOf(source.DataType);
                    if (source.DataType == Type::I1)
                    {
                        if (op.Code != Opcode::ZeroExtend)
                        {
                            return std::nullopt;
                        }
                        const std::optional<x86::CondCode> condition = conditionOf(op.Operands[0]);
                        if (!condition)
                        {
                            return std::nullopt;
                        }
                        reg = fresh();
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(0) });
                        inst(setccOf(*condition), { gpOf(reg, 8) });
                        break;
                    }
                    const InstId id = op.Code == Opcode::ZeroExtend ? x86::Inst::kIdMovzx : x86::Inst::kIdMovsx;
                    if (from == width)
                    {
                        reg = *compute(op.Operands[0]);
                        break;
                    }
                    if (source.Code == Opcode::Load && m_Foldable[op.Operands[0]])
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(source.Operands[0], from / 8, form);
                        if (!memory)
                        {
                            return std::nullopt;
                        }
                        reg = fresh();
                        inst(id, { gpOf(reg, width < 32 ? 32 : width), *memory });
                        break;
                    }
                    const std::optional<std::uint32_t> inner = compute(op.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(id, { gpOf(reg, 32), gpOf(*inner, from) });
                    break;
                }
                case Opcode::Insert: {
                    // A register's low byte or word replaced.
                    if (op.Immediate != 0 || (op.Auxiliary != 8 && op.Auxiliary != 16) || width != 32)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> whole = compute(op.Operands[0]);
                    if (!whole)
                    {
                        return std::nullopt;
                    }
                    // SETcc into the low byte.
                    const Op& partOp = opOf(op.Operands[1]);
                    if (op.Auxiliary == 8 && partOp.Code == Opcode::ZeroExtend && opOf(partOp.Operands[0]).DataType == Type::I1)
                    {
                        if (const std::optional<x86::CondCode> condition = conditionOf(partOp.Operands[0]))
                        {
                            reg = fresh();
                            copy(gpOf(reg, 64), gpOf(*whole, 64));
                            inst(setccOf(*condition), { gpOf(reg, 8) });
                            break;
                        }
                    }
                    const std::optional<Operand> part = operandOf(op.Operands[1], op.Auxiliary, true, true);
                    if (!part)
                    {
                        return std::nullopt;
                    }
                    // The part's operation, done in place.
                    if (m_Value[value] != Nothing)
                    {
                        return m_Value[value];
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*whole, 64));
                    inst(x86::Inst::kIdMov, { gpOf(reg, op.Auxiliary), *part });
                    break;
                }
                case Opcode::FloatToInt: {
                    // CVTTSS2SI, or CVTSS2SI where the single is rounded as MXCSR says, which
                    // is the title's.
                    std::uint32_t single = op.Operands[0];
                    InstId id = x86::Inst::kIdCvttss2si;
                    const Op& rounded = opOf(single);
                    if (rounded.Code == Opcode::FRound)
                    {
                        if (!isVectorRounding(rounded.Operands[1]))
                        {
                            return std::nullopt;
                        }
                        id = x86::Inst::kIdCvtss2si;
                        single = rounded.Operands[0];
                    }
                    if (width != 32 || opOf(single).DataType != Type::F32)
                    {
                        return std::nullopt;
                    }
                    const std::optional<Operand> source = vectorOperandOf(single, 4);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(id, { gpOf(reg, 32), *source });
                    break;
                }
                case Opcode::SignMask: {
                    if (static_cast<bil::LaneFormat>(op.Auxiliary) != bil::LaneFormat::F32x4)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> vector = compute(op.Operands[0]);
                    if (!vector)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(x86::Inst::kIdMovmskps, { gpOf(reg, 32), vecOf(*vector) });
                    break;
                }
                case Opcode::Select: {
                    const std::optional<x86::CondCode> condition = conditionOf(op.Operands[0]);
                    if (!condition || width < 16)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> otherwise = compute(op.Operands[2]);
                    const std::optional<Operand> chosen = operandOf(op.Operands[1], width, false, true);
                    if (!otherwise || !chosen)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*otherwise, 64));
                    inst(cmovOf(*condition), { gpOf(reg, width), *chosen });
                    break;
                }
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            // XMM registers' values.

            // Whether value is MXCSR's rounding control, as FRound takes it.
            bool isVectorRounding(std::uint32_t value) const
            {
                const Op& mode = opOf(value);
                return mode.Code == Opcode::Extract && mode.Immediate == 13 && mode.Auxiliary == 2 && opOf(mode.Operands[0]).Code == Opcode::GetState && opOf(mode.Operands[0]).Immediate == slots::MXCSR;
            }

            bool isLane(std::uint32_t value, Opcode code, bil::LaneFormat lanes, std::uint64_t lane) const
            {
                const Op& op = opOf(value);
                return op.Code == code && static_cast<bil::LaneFormat>(op.Auxiliary) == lanes && op.Immediate == lane;
            }

            // Whether value is a single or doubleword lane 0 of vector, which its register
            // holds as it is.
            bool isLowLaneOf(std::uint32_t value, std::uint32_t vector) const
            {
                return (isLane(value, Opcode::ExtractLane, bil::LaneFormat::F32x4, 0) || isLane(value, Opcode::ExtractLane, bil::LaneFormat::I32x4, 0)) && opOf(value).Operands[0] == vector;
            }

            // value as an XMM operand of size bytes: a memory operand where its load folds,
            // or its register.
            std::optional<Operand> vectorOperandOf(std::uint32_t value, std::uint32_t size)
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::Load && m_Foldable[value] && m_Value[value] == Nothing)
                {
                    AddressForm form;
                    std::optional<x86::Mem> memory = memoryOf(op.Operands[0], size, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    return *memory;
                }
                std::uint32_t source = value;
                // A doubleword lane 0 is its vector's register.
                if (op.DataType == Type::I32 && isLane(value, Opcode::ExtractLane, bil::LaneFormat::I32x4, 0))
                {
                    source = op.Operands[0];
                }
                const std::optional<std::uint32_t> reg = compute(source);
                if (!reg || !isVectorType(opOf(source).DataType))
                {
                    return std::nullopt;
                }
                return vecOf(*reg);
            }

            // Host instruction id on a copy of left, with right and an immediate where it has
            // them; the copy becomes result.
            std::optional<std::uint32_t> vectorTwoAddress(InstId id, std::uint32_t result, std::uint32_t left, const std::optional<Operand>& right, std::optional<std::uint32_t> immediate = std::nullopt)
            {
                const std::optional<std::uint32_t> source = compute(left);
                if (!source || !right)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(result);
                copy(vecOf(reg), vecOf(*source));
                if (immediate)
                {
                    inst(id, { vecOf(reg), *right, Imm(*immediate) });
                }
                else
                {
                    inst(id, { vecOf(reg), *right });
                }
                m_Value[result] = reg;
                return reg;
            }

            // Host instruction id from source, which writes a register of its own's low lane.
            std::optional<std::uint32_t> vectorUnary(InstId id, std::uint32_t result, const std::optional<Operand>& source)
            {
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(result);
                inst(id, { vecOf(reg), *source });
                m_Value[result] = reg;
                return reg;
            }

            // A vector, or a single in a register's low lane, computed into a vector
            // register once.
            std::optional<std::uint32_t> computeVector(std::uint32_t value)
            {
                using bil::LaneFormat;
                const Op& op = opOf(value);
                const auto lanes = static_cast<LaneFormat>(op.Auxiliary);
                // Single-precision ops on the low lane, and those on whole vectors, of
                // single-precision lanes where they are arithmetic.
                constexpr std::pair<Opcode, InstId> ScalarTable[] = {
                    { Opcode::FAdd, x86::Inst::kIdAddss },
                    { Opcode::FSub, x86::Inst::kIdSubss },
                    { Opcode::FMul, x86::Inst::kIdMulss },
                    { Opcode::FDiv, x86::Inst::kIdDivss },
                    { Opcode::FMin, x86::Inst::kIdMinss },
                    { Opcode::FMax, x86::Inst::kIdMaxss },
                };
                constexpr std::pair<Opcode, InstId> ScalarUnaryTable[] = {
                    { Opcode::FSqrt, x86::Inst::kIdSqrtss },
                    { Opcode::FRecip, x86::Inst::kIdRcpss },
                    { Opcode::FRSqrt, x86::Inst::kIdRsqrtss },
                };
                constexpr std::pair<Opcode, InstId> PackedTable[] = {
                    { Opcode::VAdd, x86::Inst::kIdAddps },
                    { Opcode::VSub, x86::Inst::kIdSubps },
                    { Opcode::VMul, x86::Inst::kIdMulps },
                    { Opcode::VDiv, x86::Inst::kIdDivps },
                    { Opcode::VMin, x86::Inst::kIdMinps },
                    { Opcode::VMax, x86::Inst::kIdMaxps },
                    { Opcode::VUnpackLow, x86::Inst::kIdUnpcklps },
                    { Opcode::VUnpackHigh, x86::Inst::kIdUnpckhps },
                };
                constexpr std::pair<Opcode, InstId> PackedUnaryTable[] = {
                    { Opcode::VSqrt, x86::Inst::kIdSqrtps },
                    { Opcode::VRecip, x86::Inst::kIdRcpps },
                    { Opcode::VRSqrt, x86::Inst::kIdRsqrtps },
                };
                // Bitwise ops, of lanes of any format.
                constexpr std::pair<Opcode, InstId> BitwiseTable[] = {
                    { Opcode::VAnd, x86::Inst::kIdAndps },
                    { Opcode::VOr, x86::Inst::kIdOrps },
                    { Opcode::VXor, x86::Inst::kIdXorps },
                    { Opcode::VAndNot, x86::Inst::kIdAndnps },
                };
                const auto find = [&](const auto& table) -> InstId
                {
                    for (const auto& [code, id] : table)
                    {
                        if (code == op.Code)
                        {
                            return id;
                        }
                    }
                    return x86::Inst::kIdNone;
                };
                std::uint32_t reg = Nothing;
                if (const InstId id = find(ScalarTable); id != x86::Inst::kIdNone && op.DataType == Type::F32)
                {
                    return vectorTwoAddress(id, value, op.Operands[0], vectorOperandOf(op.Operands[1], 4));
                }
                if (const InstId id = find(ScalarUnaryTable); id != x86::Inst::kIdNone && op.DataType == Type::F32)
                {
                    return vectorUnary(id, value, vectorOperandOf(op.Operands[0], 4));
                }
                if (const InstId id = find(PackedTable); id != x86::Inst::kIdNone && lanes == LaneFormat::F32x4)
                {
                    return vectorTwoAddress(id, value, op.Operands[0], vectorOperandOf(op.Operands[1], 16));
                }
                if (const InstId id = find(PackedUnaryTable); id != x86::Inst::kIdNone && lanes == LaneFormat::F32x4)
                {
                    return vectorUnary(id, value, vectorOperandOf(op.Operands[0], 16));
                }
                if (const InstId id = find(BitwiseTable); id != x86::Inst::kIdNone)
                {
                    return vectorTwoAddress(id, value, op.Operands[0], vectorOperandOf(op.Operands[1], 16));
                }
                switch (op.Code)
                {
                case Opcode::Const:
                    // Zero, the only vector the lifter writes.
                    if (op.DataType != Type::V128 || op.Immediate != 0 || op.Auxiliary != 0)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    inst(x86::Inst::kIdXorps, { vecOf(reg), vecOf(reg) });
                    break;
                case Opcode::Load: {
                    const std::uint32_t size = op.DataType == Type::V128 ? 16 : 4;
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(op.Operands[0], size, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    reg = hinted(value);
                    inst(size == 16 ? x86::Inst::kIdMovups : x86::Inst::kIdMovss, { vecOf(reg), *memory });
                    break;
                }
                case Opcode::ExtractLane:
                    // A single in lane 0 is its vector's register.
                    if (!isLane(value, Opcode::ExtractLane, LaneFormat::F32x4, 0))
                    {
                        return std::nullopt;
                    }
                    return compute(op.Operands[0]);
                case Opcode::IntToFloat: {
                    // CVTSI2SS into a register of its own.
                    const std::optional<Operand> integer = opOf(op.Operands[0]).DataType == Type::I32 ? operandOf(op.Operands[0], 32, false, true) : std::nullopt;
                    return vectorUnary(x86::Inst::kIdCvtsi2ss, value, integer);
                }
                case Opcode::VFCmp:
                    if (lanes != LaneFormat::F32x4 || op.Immediate > 7)
                    {
                        return std::nullopt;
                    }
                    return vectorTwoAddress(x86::Inst::kIdCmpps, value, op.Operands[0], vectorOperandOf(op.Operands[1], 16), static_cast<std::uint32_t>(op.Immediate));
                case Opcode::VShuffle: {
                    // SHUFPS: lanes 0 and 1 from the first operand, 2 and 3 from the second.
                    if (lanes != LaneFormat::F32x4)
                    {
                        return std::nullopt;
                    }
                    std::uint32_t order = 0;
                    for (std::uint32_t i = 0; i < 4; i++)
                    {
                        const auto from = static_cast<std::uint32_t>((op.Immediate >> (i * 4)) & 0xF);
                        const std::uint32_t first = i < 2 ? 0 : 4;
                        if (from < first || from >= first + 4)
                        {
                            return std::nullopt;
                        }
                        order |= (from - first) << (i * 2);
                    }
                    return vectorTwoAddress(x86::Inst::kIdShufps, value, op.Operands[0], vectorOperandOf(op.Operands[1], 16), order);
                }
                case Opcode::InsertLane:
                    return insertLane(value);
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            // A vector with one lane replaced, as SSE's moves and scalar ops leave it.
            std::optional<std::uint32_t> insertLane(std::uint32_t value)
            {
                using bil::LaneFormat;
                const Op& op = opOf(value);
                const auto lanes = static_cast<LaneFormat>(op.Auxiliary);
                const std::uint32_t whole = op.Operands[0];
                const std::uint32_t part = op.Operands[1];
                const Op& partOp = opOf(part);
                if (lanes == LaneFormat::I64x2 && op.Immediate <= 1)
                {
                    // MOVLPS and MOVHPS loads; MOVHLPS and MOVLHPS.
                    if (partOp.Code == Opcode::Load && m_Foldable[part] && m_Value[part] == Nothing)
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(partOp.Operands[0], 8, form);
                        return vectorTwoAddress(op.Immediate == 0 ? x86::Inst::kIdMovlps : x86::Inst::kIdMovhps, value, whole, memory ? std::optional<Operand>(*memory) : std::nullopt);
                    }
                    if (partOp.Code == Opcode::ExtractLane && static_cast<LaneFormat>(partOp.Auxiliary) == LaneFormat::I64x2 && partOp.Immediate == 1 - op.Immediate && opOf(partOp.Operands[0]).DataType == Type::V128)
                    {
                        const std::optional<std::uint32_t> source = compute(partOp.Operands[0]);
                        return vectorTwoAddress(op.Immediate == 0 ? x86::Inst::kIdMovhlps : x86::Inst::kIdMovlhps, value, whole, source ? std::optional<Operand>(vecOf(*source)) : std::nullopt);
                    }
                    return std::nullopt;
                }
                if ((lanes != LaneFormat::F32x4 && lanes != LaneFormat::I32x4) || op.Immediate != 0)
                {
                    return std::nullopt;
                }
                // MOVSS and loads of a single, which zero the rest.
                const Op& wholeOp = opOf(whole);
                if (wholeOp.Code == Opcode::Const && wholeOp.Immediate == 0 && wholeOp.Auxiliary == 0 && partOp.Code == Opcode::Load && m_Foldable[part] && m_Value[part] == Nothing)
                {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(partOp.Operands[0], 4, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    const std::uint32_t reg = hinted(value);
                    inst(x86::Inst::kIdMovss, { vecOf(reg), *memory });
                    m_Value[value] = reg;
                    return reg;
                }
                // A scalar op on the vector's own low lane, done in place, used nowhere else.
                if (m_Users[part] == 1 && m_Value[part] == Nothing)
                {
                    for (const auto& [code, id] : { std::pair{ Opcode::FAdd, x86::Inst::kIdAddss }, std::pair{ Opcode::FSub, x86::Inst::kIdSubss }, std::pair{ Opcode::FMul, x86::Inst::kIdMulss }, std::pair{ Opcode::FDiv, x86::Inst::kIdDivss }, std::pair{ Opcode::FMin, x86::Inst::kIdMinss }, std::pair{ Opcode::FMax, x86::Inst::kIdMaxss } })
                    {
                        if (partOp.Code == code && partOp.DataType == Type::F32 && isLowLaneOf(partOp.Operands[0], whole))
                        {
                            const std::optional<std::uint32_t> reg = vectorTwoAddress(id, value, whole, vectorOperandOf(partOp.Operands[1], 4));
                            if (reg)
                            {
                                m_Value[part] = *reg;
                            }
                            return reg;
                        }
                    }
                    if (partOp.Code == Opcode::IntToFloat && opOf(partOp.Operands[0]).DataType == Type::I32)
                    {
                        const std::optional<std::uint32_t> reg = vectorTwoAddress(x86::Inst::kIdCvtsi2ss, value, whole, operandOf(partOp.Operands[0], 32, false, true));
                        if (reg)
                        {
                            m_Value[part] = *reg;
                        }
                        return reg;
                    }
                }
                // Any single or doubleword lane: MOVSS from its register.
                return vectorTwoAddress(x86::Inst::kIdMovss, value, whole, vectorOperandOf(part, 4).and_then([](const Operand& operand) -> std::optional<Operand>
                {
                    return operand.is_reg() ? std::optional<Operand>(operand) : std::nullopt;
                }));
            }

            static InstId setccOf(x86::CondCode condition)
            {
                return x86::Inst::setcc_from_cond(condition);
            }

            static InstId cmovOf(x86::CondCode condition)
            {
                return x86::Inst::cmovcc_from_cond(condition);
            }

            // An arithmetic op whose flags no title instruction reads: its host instruction,
            // which leaves RFLAGS as nothing may read it.
            std::optional<std::uint32_t> clobbering(std::uint32_t value)
            {
                const Op& op = opOf(value);
                const std::uint32_t width = widthOf(op.DataType);
                constexpr std::pair<Opcode, InstId> ClobberingTable[] = {
                    { Opcode::Add, x86::Inst::kIdAdd },
                    { Opcode::Sub, x86::Inst::kIdSub },
                    { Opcode::And, x86::Inst::kIdAnd },
                    { Opcode::Or, x86::Inst::kIdOr },
                    { Opcode::Xor, x86::Inst::kIdXor },
                    { Opcode::Neg, x86::Inst::kIdNeg },
                };
                InstId id = x86::Inst::kIdNone;
                for (const auto& [code, form] : ClobberingTable)
                {
                    if (code == op.Code)
                    {
                        id = form;
                    }
                }
                std::optional<Operand> right;
                if (op.Code != Opcode::Neg)
                {
                    right = operandOf(op.Operands[1], width, true, true);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                }
                const std::optional<std::uint32_t> reg = twoAddress(id, value, op.Operands[0], op.Code == Opcode::Neg ? Nothing : op.Operands[1], width, right);
                garble(AllFlags);
                return reg;
            }

            // ADC and SBB whose flags nothing reads: (left op right) op zext(carry), where
            // RFLAGS still holds carry once the operands are computed.
            std::optional<std::uint32_t> withCarry(std::uint32_t value)
            {
                const Op& op = opOf(value);
                const Op& outer = opOf(op.Operands[1]);
                const Op& inner = opOf(op.Operands[0]);
                if (outer.Code != Opcode::ZeroExtend || opOf(outer.Operands[0]).DataType != Type::I1 || inner.Code != op.Code || !isWidth(value))
                {
                    return std::nullopt;
                }
                const std::uint32_t width = widthOf(op.DataType);
                if (!compute(inner.Operands[0]))
                {
                    return std::nullopt;
                }
                const std::optional<Operand> right = operandOf(inner.Operands[1], width, true, true);
                if (!right || !holds(Carry, outer.Operands[0]))
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> reg = twoAddress(op.Code == Opcode::Add ? x86::Inst::kIdAdc : x86::Inst::kIdSbb, value, inner.Operands[0], inner.Operands[1], width, right);
                garble(AllFlags);
                return reg;
            }

            // A shift, rotate or IMUL whose flags nothing reads.
            std::optional<std::uint32_t> wide(std::uint32_t value)
            {
                const Op& op = opOf(value);
                const std::uint32_t width = widthOf(op.DataType);
                WideShape shape;
                if (isRotate(op.Code))
                {
                    std::uint32_t count = op.Operands[1];
                    if (opOf(count).Code == Opcode::Truncate)
                    {
                        count = opOf(count).Operands[0];
                    }
                    if (opOf(count).Code != Opcode::Const || !isWidth(value))
                    {
                        return std::nullopt;
                    }
                    shape = { .Kind = op.Code == Opcode::RotateLeft ? Form::RotateLeft : Form::RotateRight, .Left = op.Operands[0], .Count = static_cast<std::uint32_t>(opOf(count).Immediate) };
                }
                else if (const std::optional<WideShape> found = wideShape(value))
                {
                    shape = *found;
                }
                else
                {
                    return std::nullopt;
                }
                std::optional<Operand> right = Imm(static_cast<std::int64_t>(shape.Count));
                if (shape.Kind == Form::Multiply)
                {
                    right = operandOf(shape.Right, width, true, true);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                }
                const std::optional<std::uint32_t> reg = twoAddress(infoOf(shape.Kind).Id, value, shape.Left, shape.Kind == Form::Multiply ? shape.Right : Nothing, width, right);
                leaveFlags(shape.Kind, shape.Count);
                return reg;
            }

            // Host instruction id on the memory left was loaded from, where result goes back
            // there and nowhere else: whether it could, or nothing where it is not such an
            // operation. The store is then done.
            std::optional<bool> onMemory(InstId id, std::uint32_t result, std::uint32_t left, std::uint32_t width, const std::optional<Operand>& right)
            {
                constexpr InstId MemoryFormTable[] = {
                    x86::Inst::kIdAdd,
                    x86::Inst::kIdSub,
                    x86::Inst::kIdAdc,
                    x86::Inst::kIdSbb,
                    x86::Inst::kIdAnd,
                    x86::Inst::kIdOr,
                    x86::Inst::kIdXor,
                    x86::Inst::kIdInc,
                    x86::Inst::kIdDec,
                    x86::Inst::kIdNeg,
                };
                const std::uint32_t stored = result != Nothing ? m_StoredInto[result] : Nothing;
                if (stored == Nothing || m_Value[left] != Nothing || opOf(left).Code != Opcode::Load || (right && right->is_mem()) || std::ranges::find(MemoryFormTable, id) == std::end(MemoryFormTable))
                {
                    return std::nullopt;
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(opOf(left).Operands[0], width / 8, form);
                if (!memory)
                {
                    return false;
                }
                if (right)
                {
                    inst(id, { *memory, *right });
                }
                else
                {
                    inst(id, { *memory });
                }
                if (!form.Stack)
                {
                    pendMarks(form, width / 8);
                }
                m_StoreDone[stored] = true;
                return true;
            }

            // Host instruction id on a copy of left, with right, the operand of value right
            // where it has one; the copy becomes result. Where result goes back into the low
            // byte or word of the register left was taken from, the copy is of that whole
            // register, which becomes the Insert's value too; where right is left, the copy
            // is both operands, so that left need not outlive it.
            std::optional<std::uint32_t> twoAddress(InstId id, std::uint32_t result, std::uint32_t left, std::uint32_t rightValue, std::uint32_t width, const std::optional<Operand>& right)
            {
                if (const std::optional<bool> done = onMemory(id, result, left, width, right))
                {
                    return *done ? std::optional<std::uint32_t>(Nothing) : std::nullopt;
                }
                const std::uint32_t inserted = result != Nothing ? m_InsertedInto[result] : Nothing;
                const bool inPlace = inserted != Nothing && m_Value[inserted] == Nothing && width < 32 && isLowPartOf(left, opOf(inserted).Operands[0], width);
                const std::uint32_t target = inPlace ? inserted : result;
                const std::optional<std::uint32_t> source = compute(inPlace ? opOf(inserted).Operands[0] : left);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(target);
                const std::uint8_t hint = m_Code.Registers[reg].Hint;
                if (id == x86::Inst::kIdImul && right && right->is_imm() && !inPlace)
                {
                    // IMUL by a constant writes a register of its own.
                    inst(id, { gpOf(reg, width), gpOf(*source, width), *right });
                    if (result != Nothing)
                    {
                        m_Value[result] = reg;
                    }
                    return reg;
                }
                // Where the source dies at the copy, its register passes on: it may as well
                // be the one the result wants. The last such copy is where it dies, unless
                // it is a slot's value and has that slot's home.
                if (!m_HintOwn[*source] && hint != 0xFF)
                {
                    m_Code.Registers[*source].Hint = hint;
                }
                copy(gpOf(reg, 64), gpOf(*source, 64));
                if (!right)
                {
                    inst(id, { gpOf(reg, width) });
                }
                else if (rightValue == left && right->is_reg())
                {
                    inst(id, { gpOf(reg, width), gpOf(reg, width) });
                }
                else
                {
                    inst(id, { gpOf(reg, width), *right });
                }
                if (result != Nothing)
                {
                    m_Value[result] = reg;
                }
                if (inPlace)
                {
                    m_Value[inserted] = reg;
                }
                return reg;
            }

            // RFLAGS no longer holds those flags: the current instruction's code changed
            // them.
            // The flags a shift, rotate or IMUL by count leaves: those it defines, which the
            // passes found nothing reads, garbage; those the title's leaves undefined, as
            // Held::Kind::Undefined; the rest as they were.
            void leaveFlags(Form kind, std::uint32_t count)
            {
                std::uint8_t defined = 0;
                std::uint8_t undefined = 0;
                const bool once = (count & 31) == 1;
                if (kind == Form::Multiply)
                {
                    defined = bitOf(Carry) | bitOf(Overflow);
                    undefined = bitOf(Parity) | bitOf(Adjust) | bitOf(Zero) | bitOf(Sign);
                }
                else if ((count & 31) == 0)
                {
                    return;
                }
                else if (kind == Form::RotateLeft || kind == Form::RotateRight)
                {
                    defined = bitOf(Carry) | (once ? bitOf(Overflow) : 0);
                    undefined = once ? 0 : bitOf(Overflow);
                }
                else
                {
                    defined = bitOf(Carry) | bitOf(Parity) | bitOf(Zero) | bitOf(Sign) | (once ? bitOf(Overflow) : 0);
                    undefined = bitOf(Adjust) | (once ? 0 : bitOf(Overflow));
                }
                garble(defined);
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((undefined & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Undefined, .Op = m_FlagSlot[flag], .Instruction = m_Instruction };
                    }
                }
            }

            void garble(std::uint8_t flags)
            {
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((flags & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Op = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // value as an operand of width bits: an immediate, a memory operand where its
            // load folds, or its register.
            std::optional<Operand> operandOf(std::uint32_t value, std::uint32_t width, bool immediate, bool memory)
            {
                const Op& op = opOf(value);
                if (immediate && op.Code == Opcode::Const && m_Value[value] == Nothing)
                {
                    return Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(static_cast<std::uint32_t>(op.Immediate))));
                }
                if (memory && op.Code == Opcode::Load && m_Foldable[value] && m_Value[value] == Nothing)
                {
                    AddressForm form;
                    std::optional<x86::Mem> mem = memoryOf(op.Operands[0], width / 8, form);
                    if (!mem)
                    {
                        return std::nullopt;
                    }
                    return *mem;
                }
                const std::optional<std::uint32_t> reg = compute(value);
                if (!reg)
                {
                    return std::nullopt;
                }
                return gpOf(*reg, width);
            }

            // The flags group's host instruction.
            bool emitGroup(Group& group)
            {
                group.Emitted = true;
                const FormInfo& info = infoOf(group.Kind);
                const std::uint32_t width = widthOf(opOf(group.Left).DataType);
                if (group.CarryIn != Nothing && !holds(Carry, group.CarryIn))
                {
                    return failed(m_Held[Carry].Instruction != Nothing ? m_Held[Carry].Instruction : m_Instruction);
                }
                if (group.Kind == Form::FloatCompare)
                {
                    const std::optional<std::uint32_t> left = compute(group.Left);
                    const std::optional<Operand> right = vectorOperandOf(group.Right, 4);
                    if (!left || !right)
                    {
                        return failed(m_Instruction);
                    }
                    inst(info.Id, { vecOf(*left), *right });
                    holdFlags(group);
                    return true;
                }
                const bool needed = group.Result != Nothing && m_Needed[group.Result];
                const bool unary = group.Kind == Form::Increment || group.Kind == Form::Decrement || group.Kind == Form::Negate;
                const bool counted = group.Kind >= Form::ShiftLeft;
                std::optional<Operand> right;
                if (counted)
                {
                    right = Imm(static_cast<std::int64_t>(group.Count));
                }
                else if (!unary)
                {
                    right = operandOf(group.Right, width, true, true);
                    if (!right)
                    {
                        return failed(m_Instruction);
                    }
                }
                if (!needed && (group.Kind == Form::Sub || group.Kind == Form::And))
                {
                    // CMP and TEST, whose left operand may be memory where the right is
                    // not.
                    const bool rightInMemory = right->is_mem();
                    const std::optional<Operand> left = operandOf(group.Left, width, false, !rightInMemory);
                    if (!left)
                    {
                        return failed(m_Instruction);
                    }
                    Operand second = *right;
                    Operand first = *left;
                    if (group.Kind == Form::And && first.is_reg() && second.is_mem())
                    {
                        std::swap(first, second);
                    }
                    inst(group.Kind == Form::Sub ? x86::Inst::kIdCmp : x86::Inst::kIdTest, { first, second });
                }
                else if (!twoAddress(info.Id, group.Result, group.Left, unary || counted ? Nothing : group.Right, width, right))
                {
                    return failed(m_Instruction);
                }
                holdFlags(group);
                return true;
            }

            // RFLAGS as group's host instruction left it.
            void holdFlags(const Group& group)
            {
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    const std::uint8_t bit = bitOf(flag);
                    if ((group.Defined & bit) != 0 && group.Written[flag] != Nothing)
                    {
                        m_Held[flag] = { .What = Held::Kind::Value, .Op = group.Written[flag], .Instruction = m_Instruction };
                    }
                    else if ((group.Undefined & bit) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Undefined, .Op = m_FlagSlot[flag], .Instruction = m_Instruction };
                    }
                    else if ((group.Defined & bit) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Op = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // Addresses.

            bool place(AddressForm& form, std::uint32_t value, std::uint32_t shift)
            {
                if (shift == 0 && form.Base == Nothing)
                {
                    form.Base = value;
                    return true;
                }
                if (form.Index == Nothing)
                {
                    form.Index = value;
                    form.Shift = shift;
                    return true;
                }
                return false;
            }

            // Whether value is ESP's, as the instruction starts or after it moves.
            bool isStackValue(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                return (op.Code == Opcode::GetState && op.Immediate == slots::ESP) || m_Slot[slots::ESP] == value;
            }

            // A byte or word from above bit 0, as AH and its kind: RORX brings it to the
            // bottom without changing the flags.
            std::optional<std::uint32_t> extractHigh(std::uint32_t value)
            {
                const Op& op = opOf(value);
                const std::uint32_t width = widthOf(op.DataType);
                const std::uint32_t field = op.Auxiliary;
                if (!m_BMI2 || (field != 8 && field != 16) || op.Immediate + field > widthOf(opOf(op.Operands[0]).DataType) || width < field)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(op.Operands[0]);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint32_t reg = hinted(value);
                inst(x86::Inst::kIdRorx, { gpOf(reg, 32), gpOf(*source, 32), Imm(static_cast<std::int64_t>(op.Immediate)) });
                if (width > field)
                {
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, field) });
                }
                m_Value[value] = reg;
                return reg;
            }

            // Whether part is whole's low width bits.
            bool isLowPartOf(std::uint32_t part, std::uint32_t whole, std::uint32_t width) const
            {
                const Op& op = opOf(part);
                if (op.Operands[0] != whole || widthOf(op.DataType) != width)
                {
                    return false;
                }
                return op.Code == Opcode::Truncate || (op.Code == Opcode::Extract && op.Immediate == 0);
            }

            // Whether value can be computed later by one LEA, from values already in
            // registers and constants.
            bool deferrable(std::uint32_t value) const
            {
                if (m_Value[value] != Nothing)
                {
                    return true;
                }
                std::uint32_t registers = 0;
                std::uint32_t scaled = 0;
                return opOf(value).DataType == Type::I32 && !m_Covered[value] && (splittable(value) || scaleOf(value)) && fitsLEA(value, registers, scaled);
            }

            bool fitsLEA(std::uint32_t value, std::uint32_t& registers, std::uint32_t& scaled) const
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::Const)
                {
                    return true;
                }
                if (m_Value[value] != Nothing)
                {
                    return ++registers <= 2;
                }
                if (scaleOf(value) && m_Value[op.Operands[0]] != Nothing)
                {
                    // The index: one register, and the only one scaled.
                    scaled++;
                    return ++registers <= 2 && scaled <= 1;
                }
                if (op.DataType != Type::I32 || m_Covered[value] || !splittable(value))
                {
                    return false;
                }
                const std::uint32_t groupAt = m_GroupAt[value];
                if (groupAt != Nothing && m_Groups[groupAt].Kind != Form::None && m_Groups[groupAt].Result == value)
                {
                    return false;
                }
                if (op.Code == Opcode::Add)
                {
                    return fitsLEA(op.Operands[0], registers, scaled) && fitsLEA(op.Operands[1], registers, scaled);
                }
                return fitsLEA(op.Operands[0], registers, scaled);
            }

            // Where value is an index scaled as an address scales it, a shift left by one to
            // three not computed yet: the shift.
            std::optional<std::uint32_t> scaleOf(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                if (op.Code != Opcode::ShiftLeft || op.DataType != Type::I32 || m_Value[value] != Nothing || m_Covered[value] || opOf(op.Operands[1]).Code != Opcode::Const)
                {
                    return std::nullopt;
                }
                const std::uint64_t shift = opOf(op.Operands[1]).Immediate;
                if (shift < 1 || shift > 3)
                {
                    return std::nullopt;
                }
                return static_cast<std::uint32_t>(shift);
            }

            // Whether value is an address's arithmetic: an Add, or a Sub of a constant.
            bool splittable(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                return op.Code == Opcode::Add || (op.Code == Opcode::Sub && opOf(op.Operands[1]).Code == Opcode::Const);
            }

            // The registers an address needs for value, split as address splits it.
            std::uint32_t registersOf(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::Const)
                {
                    return 0;
                }
                if (op.DataType != Type::I32 || m_Value[value] != Nothing || m_Covered[value] || !splittable(value))
                {
                    return 1;
                }
                return registersOf(op.Operands[0]) + (op.Code == Opcode::Add ? registersOf(op.Operands[1]) : 0);
            }

            // value, which is splittable, as base, index and displacement from its operands,
            // with reserve registers left for what comes after it.
            bool split(std::uint32_t value, AddressForm& form, std::uint32_t reserve = 0)
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::Add)
                {
                    const std::uint32_t right = std::min(registersOf(op.Operands[1]), 1u);
                    return address(op.Operands[0], form, reserve + right) && address(op.Operands[1], form, reserve);
                }
                form.Displacement -= static_cast<std::uint32_t>(opOf(op.Operands[1]).Immediate);
                return address(op.Operands[0], form, reserve);
            }

            // value as base, index and displacement, with reserve registers left for what
            // comes after it: what is not an address's arithmetic is computed into registers.
            bool address(std::uint32_t value, AddressForm& form, std::uint32_t reserve = 0)
            {
                const Op& op = opOf(value);
                if (op.DataType != Type::I32)
                {
                    return false;
                }
                if (op.Code == Opcode::Const)
                {
                    form.Displacement += static_cast<std::uint32_t>(op.Immediate);
                    return true;
                }
                // Split where its parts fit the registers the address has left; computed
                // whole otherwise, by its own LEA.
                const std::uint32_t used = (form.Base != Nothing ? 1 : 0) + (form.Index != Nothing ? 1 : 0);
                if (m_Value[value] == Nothing && !m_Covered[value] && splittable(value) && used + registersOf(value) + reserve <= 2)
                {
                    return split(value, form, reserve);
                }
                if (const std::optional<std::uint32_t> shift = scaleOf(value); shift && form.Index == Nothing)
                {
                    const std::optional<std::uint32_t> index = compute(op.Operands[0]);
                    return index && place(form, *index, *shift);
                }
                const std::optional<std::uint32_t> reg = compute(value);
                if (!reg)
                {
                    return false;
                }
                if (isStackValue(value) && form.Base == Nothing)
                {
                    form.Stack = true;
                }
                return place(form, *reg, 0);
            }

            // As LEA computes it, from 64-bit registers: the low 32 bits are the title's
            // address, wrapped as the title's.
            x86::Mem wideAddress(const AddressForm& form) const
            {
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                if (form.Base != Nothing && form.Index != Nothing)
                {
                    return x86::ptr(gpOf(form.Base, 64), gpOf(form.Index, 64), form.Shift, displacement);
                }
                if (form.Base != Nothing)
                {
                    return x86::ptr(gpOf(form.Base, 64), displacement);
                }
                const auto absolute = static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
                if (form.Index != Nothing)
                {
                    return x86::ptr_abs(absolute, gpOf(form.Index, 64), form.Shift);
                }
                return x86::ptr_abs(absolute);
            }

            x86::Mem titleAddress(const AddressForm& form) const
            {
                return wideAddress(form);
            }

            // The title memory at address, of size bytes.
            std::optional<x86::Mem> memoryOf(std::uint32_t value, std::uint32_t size, AddressForm& form)
            {
                if (!address(value, form))
                {
                    return std::nullopt;
                }
                return memoryAt(form, size);
            }

            // The title memory at form, whose registers are computed, of size bytes.
            x86::Mem memoryAt(AddressForm& form, std::uint32_t size)
            {
                form.Stack = form.Stack && form.Index == Nothing;
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                // The stack's addresses never wrap around 4 GB.
                if (form.Stack)
                {
                    if (m_Based)
                    {
                        return x86::ptr(x86::r12, gpOf(form.Base, 64), 0, displacement, size);
                    }
                    return x86::ptr(gpOf(form.Base, 64), displacement, size);
                }
                const bool registers = form.Base != Nothing || form.Index != Nothing;
                if (!m_Based)
                {
                    if (form.Base != Nothing && form.Index != Nothing)
                    {
                        return x86::ptr(gpOf(form.Base, 32), gpOf(form.Index, 32), form.Shift, displacement, size);
                    }
                    if (form.Base != Nothing)
                    {
                        return x86::ptr(gpOf(form.Base, 32), displacement, size);
                    }
                    if (form.Index != Nothing)
                    {
                        return x86::ptr_abs(form.Displacement, gpOf(form.Index, 32), form.Shift, size);
                    }
                    if (displacement >= 0)
                    {
                        return x86::ptr_abs(form.Displacement, size);
                    }
                }
                else
                {
                    const bool shortDisplacement = displacement > -0x10000 && displacement < 0x10000;
                    if (form.Base != Nothing && form.Index == Nothing && shortDisplacement)
                    {
                        return x86::ptr(x86::r12, gpOf(form.Base, 64), 0, displacement, size);
                    }
                    if (!registers && displacement >= 0)
                    {
                        return x86::ptr(x86::r12, displacement, size);
                    }
                }
                // The address computed into a register of its own.
                const std::uint32_t reg = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                form = { .Base = reg, .Index = Nothing, .Shift = 0, .Displacement = 0, .Stack = false };
                if (m_Based)
                {
                    return x86::ptr(x86::r12, gpOf(reg, 64), 0, 0, size);
                }
                return x86::ptr(gpOf(reg, 32), 0, size);
            }

            const bil::Block& m_Block;
            const std::vector<Op>& m_Ops;
            std::span<const BlockInstruction> m_Instructions;
            bool m_Based;
            bool m_BMI2;
            MachineBlock& m_Code;

            std::uint32_t m_At = 0;
            Address m_Source = 0;
            std::uint32_t m_Instruction = 0;
            std::uint32_t m_Failed = 0;

            // Kept from block to block, so that selection stops allocating once they have
            // grown.
            static thread_local inline std::vector<std::uint32_t> s_Value;
            static thread_local inline std::vector<bool> s_Covered;
            static thread_local inline std::vector<bool> s_Needed;
            static thread_local inline std::vector<bool> s_Foldable;
            static thread_local inline std::vector<std::uint32_t> s_FinalSlot;
            static thread_local inline std::vector<std::uint32_t> s_FirstSlot;
            static thread_local inline std::vector<Group> s_Groups;
            static thread_local inline std::vector<PendingMarks> s_PendingMarks;
            static thread_local inline std::vector<std::uint32_t> s_GroupAt;
            static thread_local inline std::vector<std::uint32_t> s_InsertedInto;
            static thread_local inline std::vector<bool> s_HintOwn;
            static thread_local inline std::vector<std::uint32_t> s_Users;
            static thread_local inline std::vector<std::uint32_t> s_User;
            static thread_local inline std::vector<std::uint32_t> s_StoredInto;
            static thread_local inline std::vector<bool> s_StoreDone;

            std::vector<std::uint32_t>& m_Value = s_Value;
            std::vector<bool>& m_Covered = s_Covered;
            std::vector<bool>& m_Needed = s_Needed;
            std::vector<bool>& m_Foldable = s_Foldable;
            std::vector<std::uint32_t>& m_FinalSlot = s_FinalSlot;
            std::vector<std::uint32_t>& m_FirstSlot = s_FirstSlot;
            std::vector<Group>& m_Groups = s_Groups;
            std::vector<PendingMarks>& m_PendingMarks = s_PendingMarks;
            std::vector<std::uint32_t>& m_GroupAt = s_GroupAt;
            // The Insert that puts each value into a register's low byte or word, if any.
            std::vector<std::uint32_t>& m_InsertedInto = s_InsertedInto;
            // Whether each register's hint is its own, not one passed back from a copy.
            std::vector<bool>& m_HintOwn = s_HintOwn;
            // How many ops use each value, flag ops RFLAGS holds aside, and the last of them.
            std::vector<std::uint32_t>& m_Users = s_Users;
            std::vector<std::uint32_t>& m_User = s_User;
            // The store that puts each operation's result back where its operand came from,
            // which the operation does on memory.
            std::vector<std::uint32_t>& m_StoredInto = s_StoredInto;
            // The stores their operation did on memory.
            std::vector<bool>& m_StoreDone = s_StoreDone;

            std::array<std::uint32_t, RegisterCount> m_Entry{};
            std::array<std::uint32_t, RegisterCount> m_Slot{};
            // The XMM registers' values: AtEntry, its register taken from its home where it
            // has one, or what the block set.
            std::array<std::uint32_t, VectorCount> m_VectorEntry{};
            std::array<std::uint32_t, VectorCount> m_VectorSlot{};
            std::array<Held, FlagCount> m_Held{};
            std::array<std::uint32_t, FlagCount> m_FlagSlot{};
        };
    }

    bool selectable(const bil::Block& block, std::uint32_t first, std::uint32_t end) noexcept
    {
        const bool divides = divisionIn(block, first, end).has_value();
        for (std::uint32_t i = first; i < end; i++)
        {
            const Op& op = block.Ops[i];
            if (std::ranges::find(SelectableTable, op.Code) == std::end(SelectableTable))
            {
                return false;
            }
            const bool dividing = op.Code == Opcode::DivUnsigned || op.Code == Opcode::DivSigned || op.Code == Opcode::RemUnsigned || op.Code == Opcode::RemSigned || op.Code == Opcode::FaultIf;
            if (dividing && !divides)
            {
                return false;
            }
            const auto slot = static_cast<std::uint32_t>(op.Immediate);
            // DF set to a constant, and read after, where the passes forward it.
            const bool sets = op.Code == Opcode::SetState && slot == slots::DF && block.Ops[op.Operands[0]].Code == Opcode::Const;
            const bool reads = op.Code == Opcode::GetState && slot == slots::DF && std::ranges::any_of(block.Ops.begin(), block.Ops.begin() + first, [](const Op& earlier)
            {
                return earlier.Code == Opcode::SetState && earlier.Immediate == slots::DF;
            });
            const bool direction = sets || reads;
            // MXCSR is read for its rounding control.
            const bool rounding = op.Code == Opcode::GetState && slot == slots::MXCSR;
            if ((op.Code == Opcode::GetState || op.Code == Opcode::SetState) && !isRegisterSlot(slot) && !isVectorSlot(slot) && !flagOfSlot(slot) && !direction && !rounding)
            {
                return false;
            }
            // 64-bit values only as the wide forms of shifts and IMUL and as an XMM
            // register's halves, which patterns take whole; others fail selection where they
            // would need a register. The x87's f80s and doubles are not selected.
            if (op.DataType == Type::F64 || op.DataType == Type::F80)
            {
                return false;
            }
            // Conversions and comparisons of singles, as SSE's: the x87's are of doubles.
            const bool fromFloat = op.Code == Opcode::FloatToInt || op.Code == Opcode::FCmpEqual || op.Code == Opcode::FCmpLess || op.Code == Opcode::FCmpUnordered;
            const bool toFloat = op.Code == Opcode::FRound || op.Code == Opcode::IntToFloat;
            if ((fromFloat && block.Ops[op.Operands[0]].DataType != Type::F32) || (toFloat && op.DataType != Type::F32))
            {
                return false;
            }
        }
        return true;
    }

    std::optional<std::uint32_t> selectBlock(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, bool bmi2, MachineBlock& code)
    {
        BlockSelector selector(block, instructions, based, bmi2, code);
        return selector.select();
    }
}
