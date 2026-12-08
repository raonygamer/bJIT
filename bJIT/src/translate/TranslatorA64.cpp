#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "execute/ThreadContext.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/FlagsA64.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RegistersA64.hpp"
#include "translate/RuleTable.hpp"
#include "translate/WatchTable.hpp"
#include "xbe/ImageMapping.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/a64.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <vector>

// The A64 translation, one title instruction at a time, with the title's state where
// RegistersA64.hpp keeps it. Every title access is [X28, Wn, UXTW], Wn the title's 32-bit
// address, so identity and based addressing translate alike.
//
// NZCV holds the title's CF as C, or, right after a subtraction, as its inverse, which is
// what A64's subtractions leave: the translation tracks which, and puts CF back as C before
// anything outside the instruction's own code may read it. Flags that no later instruction
// of the block reads before writing are not computed; at the block's end they all may be.
// AF is not kept, so the instructions that read it are not translated.
//
// x86 orders every load and store but a store before a later load, A64 does not: accesses
// through other bases than ESP and EBP, which hold the title's own frames, are ordered with
// barriers, as load-acquire and store-release would need aligned addresses, and locked
// instructions are A64 atomics, which do too. Stores through other bases than ESP mark the
// pages they write in TitleWrites' map, after the store and with a release, as on x86-64.
namespace bjit
{
    namespace
    {
        using namespace asmjit;
        using namespace a64regs;
        using a64::CondCode;

        constexpr std::uint32_t StackIndex = ESP;
        constexpr std::uint32_t FrameIndex = 5;
        // A64's NOP, which a hook's branch replaces whole.
        constexpr std::uint32_t Nop = 0xD503201F;
        // B to the instruction after it, until BlockLinker links it.
        constexpr std::uint32_t UnlinkedJump = 0x14000001;
        // No title code lies at the address a retired return check accepts.
        constexpr std::uint32_t Nowhere = 0xFFFFFFFF;

        constexpr ZydisAccessedFlagsMask CarryFlag = ZYDIS_CPUFLAG_CF;
        constexpr ZydisAccessedFlagsMask ParityFlag = ZYDIS_CPUFLAG_PF;
        // The flags NZCV holds.
        constexpr ZydisAccessedFlagsMask ConditionFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;

        a64::Mem contextField(std::size_t offset)
        {
            return a64::ptr(Context, static_cast<std::int32_t>(offset));
        }

        Imm condition(CondCode code)
        {
            return Imm(static_cast<std::uint32_t>(code));
        }

        // A title general register as a ZydisRegister names it: its index in encoding order,
        // and the bits of it the name covers.
        struct TitleRegister
        {
            std::uint32_t Index;
            std::uint32_t Shift;
            std::uint32_t Width;
        };

        std::optional<TitleRegister> titleRegister(ZydisRegister reg)
        {
            if (reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI)
            {
                return TitleRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX), 0, 32 };
            }
            if (reg >= ZYDIS_REGISTER_AX && reg <= ZYDIS_REGISTER_DI)
            {
                return TitleRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AX), 0, 16 };
            }
            if (reg >= ZYDIS_REGISTER_AL && reg <= ZYDIS_REGISTER_BL)
            {
                return TitleRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AL), 0, 8 };
            }
            if (reg >= ZYDIS_REGISTER_AH && reg <= ZYDIS_REGISTER_BH)
            {
                return TitleRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AH), 8, 8 };
            }
            return std::nullopt;
        }

        bool isTitleGPR32(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
        }

        Gp titleGPR32(ZydisRegister reg)
        {
            return title(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX));
        }

        std::uint32_t widthMask(std::uint32_t width)
        {
            return width == 32 ? 0xFFFFFFFFu : (1u << width) - 1;
        }

        // The flags an instruction leaves written whatever its operands: a shift or rotate
        // by a count that may be zero leaves them as they were.
        ZydisAccessedFlagsMask writtenFlags(const DecodedInstruction& decoded)
        {
            const ZydisAccessedFlags* flags = decoded.Instruction.cpu_flags;
            if (flags == nullptr)
            {
                return 0;
            }
            switch (decoded.Instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_SHL:
            case ZYDIS_MNEMONIC_SHR:
            case ZYDIS_MNEMONIC_SAR:
            case ZYDIS_MNEMONIC_ROL:
            case ZYDIS_MNEMONIC_ROR:
            case ZYDIS_MNEMONIC_RCL:
            case ZYDIS_MNEMONIC_RCR:
            case ZYDIS_MNEMONIC_SHLD:
            case ZYDIS_MNEMONIC_SHRD: {
                const ZydisDecodedOperand& count = decoded.Operands[decoded.Instruction.operand_count_visible - 1];
                if (count.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || (count.imm.value.u & 31) == 0)
                {
                    return 0;
                }
                break;
            }
            default:
                break;
            }
            return (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) & ArithmeticFlags;
        }

        // For each of block's instructions, the flags the code after it may read before
        // writing them; all where it leaves the block.
        std::vector<ZydisAccessedFlagsMask> flagsLiveAfter(std::span<const DecodedInstruction> block)
        {
            std::vector<ZydisAccessedFlagsMask> live(block.size());
            ZydisAccessedFlagsMask after = ArithmeticFlags;
            for (std::size_t i = block.size(); i-- > 0;)
            {
                live[i] = after;
                const DecodedInstruction& decoded = block[i];
                const ZydisAccessedFlags* flags = decoded.Instruction.cpu_flags;
                if (decoded.barrier() || flags == nullptr || decoded.Instruction.meta.category == ZYDIS_CATEGORY_CALL)
                {
                    after = ArithmeticFlags;
                    continue;
                }
                after = (after & ~writtenFlags(decoded)) | (flags->tested & ArithmeticFlags);
            }
            return live;
        }

        enum class Outcome
        {
            Continue,
            EndBlock
        };

        // The binary operations of the ALU, as the i386 sets the flags for them.
        enum class Operation
        {
            Add,
            Or,
            AddWithCarry,
            SubtractWithBorrow,
            And,
            Subtract,
            Xor,
            Compare,
            Test
        };

        enum class Atomic
        {
            Add,
            Subtract,
            And,
            Or,
            Xor,
            Exchange
        };

        // Emits the translation of one block.
        class BlockBuilder
        {
        public:
            BlockBuilder(a64::Assembler& assembler, void* exitStub, const HostFeatures& features, std::vector<CodeSpan>* spans) :
                m_Assembler(assembler),
                m_ExitStub(exitStub),
                m_Features(features),
                m_Spans(spans)
            {
            }

            // liveAfter is the flags the code after the instruction may read.
            Outcome translate(const DecodedInstruction& decoded, ZydisAccessedFlagsMask liveAfter)
            {
                const ZydisDecodedInstruction& instruction = decoded.Instruction;
                m_Instruction = &instruction;
                m_Operands = decoded.Operands.data();
                m_Address = decoded.Address;
                m_Next = decoded.next();
                m_Live = liveAfter;

                // Titles run at ring 0 and write back the CPU's caches before a device reads
                // what they wrote, but the host's memory is already what any reader sees.
                if (instruction.mnemonic == ZYDIS_MNEMONIC_WBINVD)
                {
                    return Outcome::Continue;
                }
                if (instruction.mnemonic == ZYDIS_MNEMONIC_RDTSC)
                {
                    return readTimeStampCounter();
                }
                if ((instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR || !operandsSupported())
                {
                    return unsupported();
                }
                switch (instruction.meta.category)
                {
                case ZYDIS_CATEGORY_COND_BR:
                    return conditionalBranch();
                case ZYDIS_CATEGORY_UNCOND_BR:
                    return jump();
                case ZYDIS_CATEGORY_CALL:
                    return call();
                case ZYDIS_CATEGORY_RET:
                    return ret();
                case ZYDIS_CATEGORY_SETCC:
                    return setCondition();
                case ZYDIS_CATEGORY_CMOV:
                    return conditionalMove();
                case ZYDIS_CATEGORY_STRINGOP:
                    return string();
                case ZYDIS_CATEGORY_INTERRUPT:
                case ZYDIS_CATEGORY_SYSCALL:
                case ZYDIS_CATEGORY_SYSTEM:
                    return unsupported();
                default:
                    break;
                }
                switch (instruction.mnemonic)
                {
                case ZYDIS_MNEMONIC_NOP:
                case ZYDIS_MNEMONIC_ENDBR32:
                case ZYDIS_MNEMONIC_PREFETCHNTA:
                case ZYDIS_MNEMONIC_PREFETCHT0:
                case ZYDIS_MNEMONIC_PREFETCHT1:
                case ZYDIS_MNEMONIC_PREFETCHT2:
                case ZYDIS_MNEMONIC_PREFETCHW:
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_PAUSE:
                    m_Assembler.yield();
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_LFENCE:
                case ZYDIS_MNEMONIC_SFENCE:
                case ZYDIS_MNEMONIC_MFENCE:
                    m_Assembler.dmb(Imm(a64::Predicate::DB::kISH));
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_MOV:
                    return move();
                case ZYDIS_MNEMONIC_MOVZX:
                case ZYDIS_MNEMONIC_MOVSX:
                    return extend();
                case ZYDIS_MNEMONIC_LEA:
                    return loadAddress();
                case ZYDIS_MNEMONIC_XCHG:
                    return exchange();
                case ZYDIS_MNEMONIC_ADD:
                    return binary(Operation::Add);
                case ZYDIS_MNEMONIC_OR:
                    return binary(Operation::Or);
                case ZYDIS_MNEMONIC_ADC:
                    return binary(Operation::AddWithCarry);
                case ZYDIS_MNEMONIC_SBB:
                    return binary(Operation::SubtractWithBorrow);
                case ZYDIS_MNEMONIC_AND:
                    return binary(Operation::And);
                case ZYDIS_MNEMONIC_SUB:
                    return binary(Operation::Subtract);
                case ZYDIS_MNEMONIC_XOR:
                    return binary(Operation::Xor);
                case ZYDIS_MNEMONIC_CMP:
                    return binary(Operation::Compare);
                case ZYDIS_MNEMONIC_TEST:
                    return binary(Operation::Test);
                case ZYDIS_MNEMONIC_INC:
                    return increment(Operation::Add);
                case ZYDIS_MNEMONIC_DEC:
                    return increment(Operation::Subtract);
                case ZYDIS_MNEMONIC_NEG:
                    return negate();
                case ZYDIS_MNEMONIC_NOT:
                    return complement();
                case ZYDIS_MNEMONIC_SHL:
                case ZYDIS_MNEMONIC_SHR:
                case ZYDIS_MNEMONIC_SAR:
                    return shift();
                case ZYDIS_MNEMONIC_ROL:
                case ZYDIS_MNEMONIC_ROR:
                    return rotate();
                case ZYDIS_MNEMONIC_SHLD:
                case ZYDIS_MNEMONIC_SHRD:
                    return doubleShift();
                case ZYDIS_MNEMONIC_IMUL:
                    return m_Instruction->operand_count_visible == 1 ? widen(true) : multiply();
                case ZYDIS_MNEMONIC_MUL:
                    return widen(false);
                case ZYDIS_MNEMONIC_DIV:
                    return divide(false);
                case ZYDIS_MNEMONIC_IDIV:
                    return divide(true);
                case ZYDIS_MNEMONIC_XADD:
                    return exchangeAdd();
                case ZYDIS_MNEMONIC_CMPXCHG:
                    return compareExchange();
                case ZYDIS_MNEMONIC_BT:
                case ZYDIS_MNEMONIC_BTS:
                case ZYDIS_MNEMONIC_BTR:
                case ZYDIS_MNEMONIC_BTC:
                    return bitTest();
                case ZYDIS_MNEMONIC_BSF:
                case ZYDIS_MNEMONIC_BSR:
                    return bitScan();
                case ZYDIS_MNEMONIC_BSWAP:
                    m_Assembler.rev(titleGPR32(m_Operands[0].reg.value), titleGPR32(m_Operands[0].reg.value));
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_CBW:
                    m_Assembler.sxtb(a64::w0, title(0));
                    m_Assembler.bfi(title(0), a64::w0, 0, 16);
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_CWDE:
                    m_Assembler.sxth(title(0), title(0));
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_CWD:
                    m_Assembler.sxth(a64::w0, title(0));
                    m_Assembler.asr(a64::w0, a64::w0, 16);
                    m_Assembler.bfi(title(2), a64::w0, 0, 16);
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_CDQ:
                    m_Assembler.asr(title(2), title(0), 31);
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_XLAT:
                    return translateByte();
                case ZYDIS_MNEMONIC_LAHF:
                    return loadFlags();
                case ZYDIS_MNEMONIC_SAHF:
                    return storeFlags();
                case ZYDIS_MNEMONIC_CLC:
                case ZYDIS_MNEMONIC_STC:
                    setCarryFlag(instruction.mnemonic == ZYDIS_MNEMONIC_STC);
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_CMC:
                    // The carry is kept as it is, and read as its inverse from now on.
                    m_CarryInverted = !m_CarryInverted;
                    return Outcome::Continue;
                case ZYDIS_MNEMONIC_CLD:
                case ZYDIS_MNEMONIC_STD:
                    return setDirection(instruction.mnemonic == ZYDIS_MNEMONIC_STD);
                case ZYDIS_MNEMONIC_PUSH:
                    return push();
                case ZYDIS_MNEMONIC_POP:
                    return pop();
                case ZYDIS_MNEMONIC_PUSHFD:
                    return pushFlags();
                case ZYDIS_MNEMONIC_POPFD:
                    return popFlags();
                case ZYDIS_MNEMONIC_PUSHAD:
                    return pushAll();
                case ZYDIS_MNEMONIC_POPAD:
                    return popAll();
                case ZYDIS_MNEMONIC_LEAVE:
                    m_Assembler.mov(title(StackIndex), title(FrameIndex));
                    m_Assembler.ldr(title(FrameIndex), stackSlot());
                    m_Assembler.add(title(StackIndex), title(StackIndex), 4);
                    return Outcome::Continue;
                default:
                    return unsupported();
                }
            }

            // Leaves the block for the dispatcher, which goes on at address.
            void exitTo(Address address)
            {
                setCarry(false);
                m_Assembler.mov(a64::w16, address);
                m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
                m_Assembler.b(Imm(reinterpret_cast<std::uint64_t>(m_ExitStub)));
            }

            // Goes on to the block at address: through the dispatcher until it links the jump
            // to that block. See BlockLinker.
            void linkableExit(Address address)
            {
                setCarry(false);
                Label jump = m_Assembler.new_label();
                m_Assembler.bind(jump);
                m_Assembler.embed_uint32(UnlinkedJump);
                leaveUnlinked(address, jump);
            }

            void stop(StopReason reason, Address address)
            {
                m_Assembler.mov(a64::w16, static_cast<std::uint32_t>(reason));
                m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, Stop)));
                exitTo(address);
            }

            // Puts the title's CF in C: what host code expects, and code where the
            // translation cannot know how it is kept.
            void canonicalize()
            {
                setCarry(false);
            }

            // Emits the code the block runs only on its uncommon paths, after all the rest,
            // so that the common ones fall through, and the values its code loads after them.
            void finish()
            {
                for (std::size_t i = 0; i < m_Cold.size(); i++)
                {
                    const ColdPath cold = m_Cold[i];
                    m_Assembler.bind(cold.Entry);
                    m_CarryInverted = cold.CarryInverted;
                    switch (cold.Kind)
                    {
                    case ColdKind::Call: {
                        // A return frame, then on to the callee: the jump is linked to it.
                        m_Assembler.str(a64::x30, a64::ptr_pre(a64::sp, -16));
                        Label jump = m_Assembler.new_label();
                        m_Assembler.bind(jump);
                        m_Assembler.embed_uint32(UnlinkedJump);
                        // The return frame is dropped with the others.
                        leaveUnlinked(cold.Target, jump);
                        break;
                    }
                    case ColdKind::IndirectCall:
                        // A return frame, then on to what the call looked up.
                        m_Assembler.str(a64::x30, a64::ptr_pre(a64::sp, -16));
                        m_Assembler.br(a64::x16);
                        break;
                    case ColdKind::ReturnMiss:
                        indirectExit();
                        break;
                    case ColdKind::DivideError:
                        m_Assembler.mov(a64::w16, static_cast<std::uint32_t>(FaultKind::Arithmetic));
                        m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, Fault)));
                        m_Assembler.mov(a64::w16, cold.Target);
                        m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, FaultAddress)));
                        stop(StopReason::Fault, cold.Target);
                        break;
                    }
                }
                m_Cold.clear();
                for (const Literal& literal : m_Literals)
                {
                    m_Assembler.bind(literal.At);
                    m_Assembler.embed_uint32(literal.Value);
                }
            }

            // The return checks' values, by their labels, once the code is placed.
            std::vector<Label> returnChecks() const
            {
                std::vector<Label> labels;
                for (const Literal& literal : m_Literals)
                {
                    if (literal.ReturnCheck)
                    {
                        labels.push_back(literal.At);
                    }
                }
                return labels;
            }

        private:
            enum class ColdKind : std::uint8_t
            {
                // A direct call's: pushes the return frame and goes on to the callee.
                Call,
                // An indirect call's: pushes the return frame and goes on to the host code
                // in X16, which the call looked up. One for the block.
                IndirectCall,
                // A return to another address than the one after the call: looks it up.
                ReturnMiss,
                // DIV or IDIV by zero, or to a quotient too large: the #DE fault.
                DivideError,
            };

            struct ColdPath
            {
                Label Entry;
                ColdKind Kind;
                Address Target;
                bool CarryInverted;
            };

            struct Literal
            {
                Label At;
                std::uint32_t Value;
                bool ReturnCheck;
            };

            Label cold(ColdKind kind, Address target = 0)
            {
                Label label = m_Assembler.new_label();
                m_Cold.push_back({ label, kind, target, m_CarryInverted });
                return label;
            }

            Label indirectCall()
            {
                if (!m_IndirectCall.is_valid())
                {
                    m_IndirectCall = cold(ColdKind::IndirectCall);
                }
                return m_IndirectCall;
            }

            // After a linkable jump, which leads here until linked: leaves for the dispatcher,
            // which goes on at address and links the jump.
            void leaveUnlinked(Address address, Label jump)
            {
                m_Assembler.mov(a64::w16, address);
                m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
                m_Assembler.adr(a64::x16, jump);
                m_Assembler.str(a64::x16, contextField(offsetof(ThreadContext, ExitLink)));
                m_Assembler.b(Imm(reinterpret_cast<std::uint64_t>(m_ExitStub)));
            }

            // X16 = what the table has for the title address in W15: the indirect entry that
            // checks that it is the target's, or the table's miss code, which leaves for the
            // dispatcher. See BlockLinker.
            void lookUp()
            {
                const SpanScope scope(*this, CodePart::IndirectLookup);
                m_Assembler.ldr(a64::x16, contextField(offsetof(ThreadContext, IndirectTable)));
                static_assert(BlockLinker::IndirectIndexBits == 16);
                m_Assembler.uxth(a64::w17, Target);
                m_Assembler.ldr(a64::x16, a64::ptr(a64::x16, a64::x17, a64::lsl(3)));
            }

            // Goes on to the title address in W15.
            void indirectExit()
            {
                lookUp();
                m_Assembler.br(a64::x16);
            }

            Outcome unsupported()
            {
                stop(StopReason::UnsupportedInstruction, m_Address);
                return Outcome::EndBlock;
            }

            // The dispatcher keeps the counter at the Xbox CPU's rate, and goes on past it.
            Outcome readTimeStampCounter()
            {
                m_Assembler.mov(a64::w16, static_cast<std::uint32_t>(ServiceRequest::ReadTimeStampCounter));
                m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, Service)));
                exitTo(m_Next);
                return Outcome::EndBlock;
            }

            // Whether the visible operands are what this translation handles: the title's
            // general registers, immediates, and memory through them, flat or FS-relative.
            bool operandsSupported() const
            {
                if (m_Instruction->address_width != 32)
                {
                    return false;
                }
                for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
                {
                    const ZydisDecodedOperand& operand = m_Operands[i];
                    const bool visible = i < m_Instruction->operand_count_visible;
                    switch (operand.type)
                    {
                    case ZYDIS_OPERAND_TYPE_REGISTER:
                        if (visible && !titleRegister(operand.reg.value))
                        {
                            return false;
                        }
                        break;
                    case ZYDIS_OPERAND_TYPE_MEMORY: {
                        const ZydisRegister segment = operand.mem.segment;
                        if (segment == ZYDIS_REGISTER_GS || (segment == ZYDIS_REGISTER_FS && !visible))
                        {
                            return false;
                        }
                        const ZydisRegister base = operand.mem.base;
                        const ZydisRegister index = operand.mem.index;
                        if ((base != ZYDIS_REGISTER_NONE && !isTitleGPR32(base)) || (index != ZYDIS_REGISTER_NONE && !isTitleGPR32(index)))
                        {
                            return false;
                        }
                        break;
                    }
                    case ZYDIS_OPERAND_TYPE_IMMEDIATE:
                        break;
                    default:
                        if (visible)
                        {
                            return false;
                        }
                        break;
                    }
                }
                return true;
            }

            // The flags the code after the instruction may read.

            bool conditionsLive() const
            {
                return (m_Live & ConditionFlags) != 0;
            }

            bool parityLive() const
            {
                return (m_Live & ParityFlag) != 0;
            }

            bool carryLive() const
            {
                return (m_Live & CarryFlag) != 0;
            }

            // Makes C the title's CF, or its inverse.
            void setCarry(bool inverted)
            {
                if (m_CarryInverted == inverted)
                {
                    return;
                }
                if (m_Features.FlagM)
                {
                    m_Assembler.cfinv();
                }
                else
                {
                    m_Assembler.mrs(a64::x16, NZCV);
                    m_Assembler.eor(a64::x16, a64::x16, std::uint64_t{ 1 } << C);
                    m_Assembler.msr(NZCV, a64::x16);
                }
                m_CarryInverted = inverted;
            }

            // The A64 condition for the i386 condition code in an instruction's low opcode
            // bits, but for the parity ones, which have none.
            CondCode conditionOf(std::uint32_t code)
            {
                switch (code)
                {
                case 0x0:
                    return CondCode::kVS;
                case 0x1:
                    return CondCode::kVC;
                case 0x2:
                    return m_CarryInverted ? CondCode::kCC : CondCode::kCS;
                case 0x3:
                    return m_CarryInverted ? CondCode::kCS : CondCode::kCC;
                case 0x4:
                    return CondCode::kEQ;
                case 0x5:
                    return CondCode::kNE;
                case 0x6:
                    // CF or ZF: LS, with C as CF's inverse.
                    setCarry(true);
                    return CondCode::kLS;
                case 0x7:
                    setCarry(true);
                    return CondCode::kHI;
                case 0x8:
                    return CondCode::kMI;
                case 0x9:
                    return CondCode::kPL;
                case 0xC:
                    return CondCode::kLT;
                case 0xD:
                    return CondCode::kGE;
                case 0xE:
                    return CondCode::kLE;
                default:
                    return CondCode::kGT;
                }
            }

            static bool isParityCondition(std::uint32_t code)
            {
                return code == 0xA || code == 0xB;
            }

            // out's bit 0 = whether the parity register's low byte has an odd number of ones,
            // which is PF's inverse.
            void oddParity(const Gp& out)
            {
                m_Assembler.eor(out, Parity, Parity, a64::lsr(4));
                m_Assembler.eor(out, out, out, a64::lsr(2));
                m_Assembler.eor(out, out, out, a64::lsr(1));
            }

            // W17 = the title's 32-bit address of a memory operand, wrapping as the title's
            // does, with FS's base where the operand is FS-relative and segment says to add it.
            void address(const ZydisDecodedOperand& operand, bool segment = true)
            {
                const ZydisRegister base = operand.mem.base;
                const ZydisRegister index = operand.mem.index;
                auto displacement = static_cast<std::int64_t>(static_cast<std::int32_t>(operand.mem.disp.value));
                const std::uint32_t shift = static_cast<std::uint32_t>(std::countr_zero(static_cast<std::uint32_t>(std::max<std::uint8_t>(operand.mem.scale, 1))));
                const Gp out = a64::w17;
                if (base != ZYDIS_REGISTER_NONE && index != ZYDIS_REGISTER_NONE)
                {
                    m_Assembler.add(out, titleGPR32(base), titleGPR32(index), a64::lsl(shift));
                    addImmediate(out, out, displacement);
                }
                else if (base != ZYDIS_REGISTER_NONE)
                {
                    addImmediate(out, titleGPR32(base), displacement);
                }
                else if (index != ZYDIS_REGISTER_NONE)
                {
                    m_Assembler.lsl(out, titleGPR32(index), shift);
                    addImmediate(out, out, displacement);
                }
                else
                {
                    m_Assembler.mov(out, static_cast<std::uint32_t>(displacement));
                }
                if (segment && operand.mem.segment == ZYDIS_REGISTER_FS)
                {
                    m_Assembler.ldr(a64::w16, contextField(offsetof(ThreadContext, KPCR)));
                    m_Assembler.add(out, out, a64::w16);
                }
            }

            // out = in + value, in 32 bits, without the flags.
            void addImmediate(const Gp& out, const Gp& in, std::int64_t value)
            {
                if (value == 0)
                {
                    if (out != in)
                    {
                        m_Assembler.mov(out, in);
                    }
                }
                else if (value > 0 && value < 4096)
                {
                    m_Assembler.add(out, in, value);
                }
                else if (value < 0 && value > -4096)
                {
                    m_Assembler.sub(out, in, -value);
                }
                else
                {
                    m_Assembler.mov(a64::w16, static_cast<std::uint32_t>(value));
                    m_Assembler.add(out, in, a64::w16);
                }
            }

            // Whether an access may go unordered: one to the title's stack or frames, which
            // other threads do not share.
            static bool relaxed(const ZydisDecodedOperand& operand)
            {
                return operand.mem.segment != ZYDIS_REGISTER_FS && (operand.mem.base == ZYDIS_REGISTER_ESP || operand.mem.base == ZYDIS_REGISTER_EBP);
            }

            static a64::Mem titleMemory(const Gp& address)
            {
                return a64::ptr(Base, address, a64::uxtw(0));
            }

            // Loads width bits at the title address in W17 into out, zero-extended. An
            // ordered load is followed by a barrier that keeps later loads and stores after
            // it. Load-acquire would need the address aligned, which the i386 does not.
            void load(const Gp& out, std::uint32_t width, bool unordered)
            {
                const a64::Mem memory = titleMemory(a64::w17);
                width == 8 ? m_Assembler.ldrb(out, memory) : width == 16 ? m_Assembler.ldrh(out, memory)
                                                                         : m_Assembler.ldr(out, memory);
                if (!unordered)
                {
                    m_Assembler.dmb(Imm(a64::Predicate::DB::kISHLD));
                }
            }

            // Stores value's low width bits at the title address in W17. An ordered store
            // comes after a barrier that keeps earlier stores before it; earlier loads are
            // kept before it by their own.
            void store(const Gp& value, std::uint32_t width, bool unordered)
            {
                if (!unordered)
                {
                    m_Assembler.dmb(Imm(a64::Predicate::DB::kISHST));
                }
                const a64::Mem memory = titleMemory(a64::w17);
                width == 8 ? m_Assembler.strb(value, memory) : width == 16 ? m_Assembler.strh(value, memory)
                                                                           : m_Assembler.str(value, memory);
            }

            // Marks the pages of a store of size bytes at the title address in address: the
            // one of its first byte, and of its last, the same one unless it crossed into the
            // next. After the store, and released, so that whoever sees a mark sees what was
            // written. See TitleWrites.
            void markWritten(const Gp& address, std::uint32_t size)
            {
                const SpanScope scope(*this, CodePart::WriteMarks);
                m_Assembler.mov(a64::w8, TitleWrites::Written);
                m_Assembler.lsr(a64::w16, address, TitleWrites::PageShift);
                m_Assembler.add(a64::x16, Marks, a64::w16, a64::uxtw(0));
                m_Assembler.stlrb(a64::w8, a64::ptr(a64::x16));
                if (size > 1)
                {
                    m_Assembler.add(a64::w16, address, size - 1);
                    m_Assembler.lsr(a64::w16, a64::w16, TitleWrites::PageShift);
                    m_Assembler.add(a64::x16, Marks, a64::w16, a64::uxtw(0));
                    m_Assembler.stlrb(a64::w8, a64::ptr(a64::x16));
                }
            }

            // An operand's value, its low width bits zero-extended: in scratch, or where a
            // 32-bit title register is, that register. A memory operand's address is in W17.
            Gp value(const ZydisDecodedOperand& operand, const Gp& scratch, std::uint32_t width)
            {
                switch (operand.type)
                {
                case ZYDIS_OPERAND_TYPE_IMMEDIATE:
                    m_Assembler.mov(scratch, static_cast<std::uint32_t>(operand.imm.value.u) & widthMask(width));
                    return scratch;
                case ZYDIS_OPERAND_TYPE_REGISTER: {
                    const TitleRegister reg = *titleRegister(operand.reg.value);
                    const Gp host = title(reg.Index);
                    if (reg.Width == 32)
                    {
                        return host;
                    }
                    if (reg.Shift != 0)
                    {
                        m_Assembler.ubfx(scratch, host, reg.Shift, reg.Width);
                    }
                    else
                    {
                        reg.Width == 8 ? m_Assembler.uxtb(scratch, host) : m_Assembler.uxth(scratch, host);
                    }
                    return scratch;
                }
                default:
                    load(scratch, width, relaxed(operand));
                    return scratch;
                }
            }

            // Where to compute an operand's new value: the 32-bit title register it is, or
            // scratch.
            static Gp destination(const ZydisDecodedOperand& operand, const Gp& scratch)
            {
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && isTitleGPR32(operand.reg.value))
                {
                    return titleGPR32(operand.reg.value);
                }
                return scratch;
            }

            // Writes value's low width bits to a register or memory operand, whose address is
            // in W17, and marks the pages a store wrote.
            void write(const ZydisDecodedOperand& operand, const Gp& value, std::uint32_t width)
            {
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    const TitleRegister reg = *titleRegister(operand.reg.value);
                    const Gp host = title(reg.Index);
                    if (reg.Width == 32)
                    {
                        if (host != value)
                        {
                            m_Assembler.mov(host, value);
                        }
                    }
                    else
                    {
                        m_Assembler.bfi(host, value, reg.Shift, reg.Width);
                    }
                    return;
                }
                store(value, width, relaxed(operand));
                if (operand.mem.base != ZYDIS_REGISTER_ESP)
                {
                    markWritten(a64::w17, width / 8);
                }
            }

            // Writes the low width bits of value to the title register index.
            void writeRegister(std::uint32_t index, const Gp& value, std::uint32_t width, std::uint32_t shift = 0)
            {
                if (width == 32)
                {
                    if (title(index) != value)
                    {
                        m_Assembler.mov(title(index), value);
                    }
                    return;
                }
                m_Assembler.bfi(title(index), value, shift, width);
            }

            // EAX in width bits, AL, AX or EAX, zero-extended.
            Gp accumulator(const Gp& scratch, std::uint32_t width)
            {
                if (width == 32)
                {
                    return title(0);
                }
                width == 8 ? m_Assembler.uxtb(scratch, title(0)) : m_Assembler.uxth(scratch, title(0));
                return scratch;
            }

            bool locked() const
            {
                return (m_Instruction->attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
            }

            // out = lhs operation rhs in width's low bits, lhs and rhs zero-extended, with the
            // flags as the i386 sets them where the code after reads them. Uses W9 to W11 and
            // W16.
            void arithmetic(Operation operation, std::uint32_t width, const Gp& out, const Gp& lhs, const Gp& rhs)
            {
                const bool flags = conditionsLive();
                const bool narrow = width != 32 && flags;
                if (operation == Operation::AddWithCarry)
                {
                    setCarry(false);
                }
                else if (operation == Operation::SubtractWithBorrow)
                {
                    setCarry(true);
                }
                if (narrow && (operation == Operation::AddWithCarry || operation == Operation::SubtractWithBorrow))
                {
                    narrowCarry(operation, width, out, lhs, rhs);
                    return;
                }
                // Narrow operations set the flags in the top bits, where A64 sets them for the
                // width it has.
                const std::uint32_t shift = narrow ? 32 - width : 0;
                const Gp left = narrow ? a64::w9 : lhs;
                const Gp result = narrow ? a64::w9 : out;
                if (narrow)
                {
                    m_Assembler.lsl(a64::w9, lhs, shift);
                }
                const Imm amount = a64::lsl(shift);
                switch (operation)
                {
                case Operation::Add:
                    flags ? m_Assembler.adds(result, left, rhs, amount) : m_Assembler.add(result, left, rhs);
                    break;
                case Operation::Subtract:
                case Operation::Compare:
                    flags ? m_Assembler.subs(result, left, rhs, amount) : m_Assembler.sub(result, left, rhs);
                    break;
                case Operation::And:
                case Operation::Test:
                    flags ? m_Assembler.ands(result, left, rhs, amount) : m_Assembler.and_(result, left, rhs);
                    break;
                case Operation::Or:
                    m_Assembler.orr(result, left, rhs, amount);
                    break;
                case Operation::Xor:
                    m_Assembler.eor(result, left, rhs, amount);
                    break;
                case Operation::AddWithCarry:
                    flags ? m_Assembler.adcs(result, left, rhs) : m_Assembler.adc(result, left, rhs);
                    break;
                case Operation::SubtractWithBorrow:
                    flags ? m_Assembler.sbcs(result, left, rhs) : m_Assembler.sbc(result, left, rhs);
                    break;
                }
                if (flags && (operation == Operation::Or || operation == Operation::Xor))
                {
                    m_Assembler.tst(result, result);
                }
                if (flags)
                {
                    m_CarryInverted = operation == Operation::Subtract || operation == Operation::Compare || operation == Operation::SubtractWithBorrow;
                }
                if (narrow)
                {
                    m_Assembler.lsr(out, a64::w9, shift);
                }
                if (parityLive())
                {
                    m_Assembler.mov(Parity, out);
                }
            }

            // ADC or SBB in 8 or 16 bits, with the flags, which come from the full 32-bit
            // result: its bit width is the carry or borrow out.
            void narrowCarry(Operation operation, std::uint32_t width, const Gp& out, const Gp& lhs, const Gp& rhs)
            {
                // C is the title's CF, or for SBB its inverse, as SBC takes it.
                if (operation == Operation::AddWithCarry)
                {
                    m_Assembler.adc(a64::w9, lhs, rhs);
                    m_Assembler.eor(a64::w16, lhs, a64::w9);
                    m_Assembler.eor(a64::w10, rhs, a64::w9);
                }
                else
                {
                    m_Assembler.sbc(a64::w9, lhs, rhs);
                    m_Assembler.eor(a64::w16, lhs, rhs);
                    m_Assembler.eor(a64::w10, lhs, a64::w9);
                }
                m_Assembler.and_(a64::w16, a64::w16, a64::w10);
                m_Assembler.ubfx(a64::w16, a64::w16, width - 1, 1);
                m_Assembler.ubfx(a64::w11, a64::w9, width, 1);
                setConditions(a64::w9, width, a64::w11, a64::w16);
                m_Assembler.mov(out, a64::w9);
                if (parityLive())
                {
                    m_Assembler.mov(Parity, out);
                }
            }

            // NZCV from a result in width's low bits, the carry in carry's bit 0 and the
            // overflow in overflow's. Uses W10 and X10.
            void setConditions(const Gp& result, std::uint32_t width, const Gp& carry, const Gp& overflow)
            {
                if (width == 32)
                {
                    m_Assembler.tst(result, result);
                }
                else
                {
                    m_Assembler.lsl(a64::w10, result, 32 - width);
                    m_Assembler.tst(a64::w10, a64::w10);
                }
                m_Assembler.mrs(a64::x10, NZCV);
                m_Assembler.orr(a64::w10, a64::w10, carry, a64::lsl(C));
                m_Assembler.orr(a64::w10, a64::w10, overflow, a64::lsl(V));
                m_Assembler.msr(NZCV, a64::x10);
                m_CarryInverted = false;
            }

            // Replaces C and V, keeping N and Z, with the bit 0 of carry and of overflow.
            void setCarryOverflow(const Gp& carry, const Gp& overflow)
            {
                m_Assembler.mrs(a64::x10, NZCV);
                m_Assembler.bfi(a64::x10, carry.x(), C, 1);
                m_Assembler.bfi(a64::x10, overflow.x(), V, 1);
                m_Assembler.msr(NZCV, a64::x10);
                m_CarryInverted = false;
            }

            // Replaces C with bit 0 of carry, keeping the rest.
            void setCarryFrom(const Gp& carry)
            {
                m_Assembler.mrs(a64::x10, NZCV);
                m_Assembler.bfi(a64::x10, carry.x(), C, 1);
                m_Assembler.msr(NZCV, a64::x10);
                m_CarryInverted = false;
            }

            void setCarryFlag(bool set)
            {
                m_Assembler.mrs(a64::x10, NZCV);
                if (set)
                {
                    m_Assembler.orr(a64::x10, a64::x10, std::uint64_t{ 1 } << C);
                }
                else
                {
                    m_Assembler.and_(a64::x10, a64::x10, ~(std::uint64_t{ 1 } << C));
                }
                m_Assembler.msr(NZCV, a64::x10);
                m_CarryInverted = false;
            }

            // An atomic operation on the title memory at W17, as a locked instruction does:
            // old = what was there, value the operand. Uses W8, W11 and X16.
            void atomic(Atomic kind, std::uint32_t width, const Gp& old, const Gp& operand)
            {
                m_Assembler.add(a64::x16, Base, a64::w17, a64::uxtw(0));
                const a64::Mem memory = a64::ptr(a64::x16);
                if (m_Features.LSE)
                {
                    Gp value = operand;
                    if (kind == Atomic::Subtract)
                    {
                        m_Assembler.neg(a64::w8, operand);
                        value = a64::w8;
                    }
                    else if (kind == Atomic::And)
                    {
                        // LDCLR clears the bits it is given.
                        m_Assembler.mvn(a64::w8, operand);
                        value = a64::w8;
                    }
                    switch (kind)
                    {
                    case Atomic::Add:
                    case Atomic::Subtract:
                        width == 8 ? m_Assembler.ldaddalb(value, old, memory) : width == 16 ? m_Assembler.ldaddalh(value, old, memory)
                                                                                            : m_Assembler.ldaddal(value, old, memory);
                        break;
                    case Atomic::And:
                        width == 8 ? m_Assembler.ldclralb(value, old, memory) : width == 16 ? m_Assembler.ldclralh(value, old, memory)
                                                                                            : m_Assembler.ldclral(value, old, memory);
                        break;
                    case Atomic::Or:
                        width == 8 ? m_Assembler.ldsetalb(value, old, memory) : width == 16 ? m_Assembler.ldsetalh(value, old, memory)
                                                                                            : m_Assembler.ldsetal(value, old, memory);
                        break;
                    case Atomic::Xor:
                        width == 8 ? m_Assembler.ldeoralb(value, old, memory) : width == 16 ? m_Assembler.ldeoralh(value, old, memory)
                                                                                            : m_Assembler.ldeoral(value, old, memory);
                        break;
                    case Atomic::Exchange:
                        width == 8 ? m_Assembler.swpalb(value, old, memory) : width == 16 ? m_Assembler.swpalh(value, old, memory)
                                                                                          : m_Assembler.swpal(value, old, memory);
                        break;
                    }
                    return;
                }
                Label retry = m_Assembler.new_label();
                m_Assembler.bind(retry);
                width == 8 ? m_Assembler.ldaxrb(old, memory) : width == 16 ? m_Assembler.ldaxrh(old, memory)
                                                                           : m_Assembler.ldaxr(old, memory);
                switch (kind)
                {
                case Atomic::Add:
                    m_Assembler.add(a64::w8, old, operand);
                    break;
                case Atomic::Subtract:
                    m_Assembler.sub(a64::w8, old, operand);
                    break;
                case Atomic::And:
                    m_Assembler.and_(a64::w8, old, operand);
                    break;
                case Atomic::Or:
                    m_Assembler.orr(a64::w8, old, operand);
                    break;
                case Atomic::Xor:
                    m_Assembler.eor(a64::w8, old, operand);
                    break;
                case Atomic::Exchange:
                    m_Assembler.mov(a64::w8, operand);
                    break;
                }
                width == 8 ? m_Assembler.stlxrb(a64::w11, a64::w8, memory) : width == 16 ? m_Assembler.stlxrh(a64::w11, a64::w8, memory)
                                                                                         : m_Assembler.stlxr(a64::w11, a64::w8, memory);
                m_Assembler.cbnz(a64::w11, retry);
            }

            // Compares the title memory at W17 with expected, zero-extended, and stores
            // desired there where they match, atomically: old = what was there. Uses W8, W11
            // and X16.
            void atomicCompareExchange(std::uint32_t width, const Gp& old, const Gp& expected, const Gp& desired)
            {
                m_Assembler.add(a64::x16, Base, a64::w17, a64::uxtw(0));
                const a64::Mem memory = a64::ptr(a64::x16);
                if (m_Features.LSE)
                {
                    m_Assembler.mov(old, expected);
                    width == 8 ? m_Assembler.casalb(old, desired, memory) : width == 16 ? m_Assembler.casalh(old, desired, memory)
                                                                                        : m_Assembler.casal(old, desired, memory);
                    return;
                }
                Label retry = m_Assembler.new_label();
                Label differs = m_Assembler.new_label();
                Label done = m_Assembler.new_label();
                m_Assembler.bind(retry);
                width == 8 ? m_Assembler.ldaxrb(old, memory) : width == 16 ? m_Assembler.ldaxrh(old, memory)
                                                                           : m_Assembler.ldaxr(old, memory);
                m_Assembler.sub(a64::w8, old, expected);
                m_Assembler.cbnz(a64::w8, differs);
                width == 8 ? m_Assembler.stlxrb(a64::w11, desired, memory) : width == 16 ? m_Assembler.stlxrh(a64::w11, desired, memory)
                                                                                         : m_Assembler.stlxr(a64::w11, desired, memory);
                m_Assembler.cbnz(a64::w11, retry);
                m_Assembler.b(done);
                m_Assembler.bind(differs);
                m_Assembler.clrex(Imm(15));
                m_Assembler.bind(done);
            }

            static std::optional<Atomic> atomicOf(Operation operation)
            {
                switch (operation)
                {
                case Operation::Add:
                    return Atomic::Add;
                case Operation::Subtract:
                    return Atomic::Subtract;
                case Operation::And:
                    return Atomic::And;
                case Operation::Or:
                    return Atomic::Or;
                case Operation::Xor:
                    return Atomic::Xor;
                default:
                    return std::nullopt;
                }
            }

            Outcome binary(Operation operation)
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                const std::uint32_t width = target.size;
                const bool writes = operation != Operation::Compare && operation != Operation::Test;
                const bool memory = target.type == ZYDIS_OPERAND_TYPE_MEMORY;
                if (memory && locked() && writes && !atomicOf(operation))
                {
                    return unsupported();
                }
                if (memory)
                {
                    address(target);
                }
                else if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp rhs = value(source, a64::w1, width);
                if (memory && locked() && writes)
                {
                    atomic(*atomicOf(operation), width, a64::w0, rhs);
                    arithmetic(operation, width, a64::w2, a64::w0, rhs);
                    markWritten(a64::w17, width / 8);
                    return Outcome::Continue;
                }
                const Gp lhs = value(target, a64::w0, width);
                const Gp out = writes ? destination(target, a64::w2) : a64::w2;
                arithmetic(operation, width, out, lhs, rhs);
                if (writes)
                {
                    write(target, out, width);
                }
                return Outcome::Continue;
            }

            // INC and DEC, which keep CF.
            Outcome increment(Operation operation)
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t width = target.size;
                const bool memory = target.type == ZYDIS_OPERAND_TYPE_MEMORY;
                if (memory)
                {
                    address(target);
                }
                const bool keepCarry = carryLive() && conditionsLive();
                if (keepCarry)
                {
                    m_Assembler.cset(a64::w5, condition(m_CarryInverted ? CondCode::kCC : CondCode::kCS));
                }
                m_Assembler.mov(a64::w1, 1);
                if (memory && locked())
                {
                    atomic(operation == Operation::Add ? Atomic::Add : Atomic::Subtract, width, a64::w0, a64::w1);
                    arithmetic(operation, width, a64::w2, a64::w0, a64::w1);
                    markWritten(a64::w17, width / 8);
                }
                else
                {
                    const Gp lhs = value(target, a64::w0, width);
                    const Gp out = destination(target, a64::w2);
                    arithmetic(operation, width, out, lhs, a64::w1);
                    write(target, out, width);
                }
                if (keepCarry)
                {
                    setCarryFrom(a64::w5);
                }
                return Outcome::Continue;
            }

            Outcome negate()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t width = target.size;
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    if (locked())
                    {
                        return unsupported();
                    }
                    address(target);
                }
                const Gp operand = value(target, a64::w0, width);
                const Gp out = destination(target, a64::w2);
                // CF is set unless the operand is zero, which is SUBS from zero's inverse carry.
                arithmetic(Operation::Subtract, width, out, a64::wzr, operand);
                write(target, out, width);
                return Outcome::Continue;
            }

            Outcome complement()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t width = target.size;
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                    if (locked())
                    {
                        m_Assembler.mov(a64::w1, widthMask(width));
                        atomic(Atomic::Xor, width, a64::w0, a64::w1);
                        markWritten(a64::w17, width / 8);
                        return Outcome::Continue;
                    }
                }
                const Gp operand = value(target, a64::w0, width);
                const Gp out = destination(target, a64::w2);
                m_Assembler.mvn(out, operand);
                write(target, out, width);
                return Outcome::Continue;
            }

            Outcome move()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                const std::uint32_t width = target.size;
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp loaded = value(source, destination(target, a64::w0), width);
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                }
                write(target, loaded, width);
                return Outcome::Continue;
            }

            // MOVZX and MOVSX.
            Outcome extend()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp loaded = value(source, a64::w0, source.size);
                const Gp out = destination(target, a64::w0);
                if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_MOVSX)
                {
                    source.size == 8 ? m_Assembler.sxtb(out, loaded) : m_Assembler.sxth(out, loaded);
                }
                else if (out != loaded)
                {
                    m_Assembler.mov(out, loaded);
                }
                write(target, out, target.size);
                return Outcome::Continue;
            }

            Outcome loadAddress()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                address(m_Operands[1], false);
                write(target, a64::w17, target.size);
                return Outcome::Continue;
            }

            Outcome exchange()
            {
                const ZydisDecodedOperand& first = m_Operands[0];
                const ZydisDecodedOperand& second = m_Operands[1];
                const std::uint32_t width = first.size;
                // With memory, always locked.
                const ZydisDecodedOperand* memory = first.type == ZYDIS_OPERAND_TYPE_MEMORY ? &first : second.type == ZYDIS_OPERAND_TYPE_MEMORY ? &second
                                                                                                                                                : nullptr;
                if (memory)
                {
                    const ZydisDecodedOperand& reg = memory == &first ? second : first;
                    address(*memory);
                    const Gp value = this->value(reg, a64::w1, width);
                    atomic(Atomic::Exchange, width, a64::w0, value);
                    markWritten(a64::w17, width / 8);
                    write(reg, a64::w0, width);
                    return Outcome::Continue;
                }
                const Gp a = value(first, a64::w0, width);
                if (a != a64::w0)
                {
                    m_Assembler.mov(a64::w0, a);
                }
                const Gp b = value(second, a64::w1, width);
                write(first, b, width);
                write(second, a64::w0, width);
                return Outcome::Continue;
            }

            Outcome exchangeAdd()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                const std::uint32_t width = target.size;
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                    const Gp addend = value(source, a64::w1, width);
                    if (addend != a64::w1)
                    {
                        m_Assembler.mov(a64::w1, addend);
                    }
                    atomic(Atomic::Add, width, a64::w0, a64::w1);
                    arithmetic(Operation::Add, width, a64::w2, a64::w0, a64::w1);
                    markWritten(a64::w17, width / 8);
                    write(source, a64::w0, width);
                    return Outcome::Continue;
                }
                const Gp lhs = value(target, a64::w0, width);
                if (lhs != a64::w0)
                {
                    m_Assembler.mov(a64::w0, lhs);
                }
                const Gp rhs = value(source, a64::w1, width);
                arithmetic(Operation::Add, width, a64::w2, a64::w0, rhs);
                write(source, a64::w0, width);
                write(target, a64::w2, width);
                return Outcome::Continue;
            }

            Outcome compareExchange()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                const std::uint32_t width = target.size;
                const bool memory = target.type == ZYDIS_OPERAND_TYPE_MEMORY;
                if (memory)
                {
                    address(target);
                }
                const Gp expected = accumulator(a64::w3, width);
                const Gp desired = value(source, a64::w1, width);
                if (memory)
                {
                    atomicCompareExchange(width, a64::w0, expected, desired);
                    markWritten(a64::w17, width / 8);
                    // ZF is whether they matched; the accumulator gets what was there, which
                    // is itself where they did.
                    m_Live |= ZYDIS_CPUFLAG_ZF;
                    arithmetic(Operation::Compare, width, a64::w2, expected, a64::w0);
                    writeRegister(0, a64::w0, width);
                    return Outcome::Continue;
                }
                const Gp current = value(target, a64::w0, width);
                if (current != a64::w0)
                {
                    m_Assembler.mov(a64::w0, current);
                }
                m_Live |= ZYDIS_CPUFLAG_ZF;
                arithmetic(Operation::Compare, width, a64::w2, expected, a64::w0);
                Label differs = m_Assembler.new_label();
                Label done = m_Assembler.new_label();
                m_Assembler.b(CondCode::kNE, differs);
                write(target, desired, width);
                m_Assembler.b(done);
                m_Assembler.bind(differs);
                writeRegister(0, a64::w0, width);
                m_Assembler.bind(done);
                return Outcome::Continue;
            }

            // The count of a shift or rotate: its immediate, masked as the i386 masks it, or
            // none where it is CL, which is then in W3, masked.
            std::optional<std::uint32_t> shiftCount(const ZydisDecodedOperand& count)
            {
                if (count.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    return static_cast<std::uint32_t>(count.imm.value.u & 31);
                }
                m_Assembler.and_(a64::w3, title(1), 31);
                return std::nullopt;
            }

            // SHL, SHR and SAR, in 64 bits, so that the last bit out is kept.
            Outcome shift()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t width = target.size;
                const std::optional<std::uint32_t> count = shiftCount(m_Operands[1]);
                if (count == 0u)
                {
                    return Outcome::Continue;
                }
                Label skip = m_Assembler.new_label();
                if (!count)
                {
                    // A zero count leaves the flags as they were, which the code after may read.
                    canonicalize();
                    m_Assembler.cbz(a64::w3, skip);
                    m_Assembler.sub(a64::w4, a64::w3, 1);
                }
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                }
                const Gp operand = value(target, a64::w0, width);
                const bool flags = conditionsLive() || parityLive();
                const auto mnemonic = m_Instruction->mnemonic;
                // X1: the shifted value, the carry in W6, the overflow in W7.
                if (mnemonic == ZYDIS_MNEMONIC_SHL)
                {
                    count ? m_Assembler.lsl(a64::x1, operand.x(), *count) : m_Assembler.lsl(a64::x1, operand.x(), a64::x3);
                    if (flags)
                    {
                        m_Assembler.ubfx(a64::x6, a64::x1, width, 1);
                        m_Assembler.ubfx(a64::w7, a64::w1, width - 1, 1);
                        m_Assembler.eor(a64::w7, a64::w7, a64::w6);
                    }
                }
                else
                {
                    const bool arithmetic = mnemonic == ZYDIS_MNEMONIC_SAR;
                    const Gp wide = arithmetic ? a64::x1 : operand.x();
                    if (arithmetic)
                    {
                        m_Assembler.sbfx(a64::x1, operand.x(), 0, width);
                    }
                    if (count)
                    {
                        if (*count > 1)
                        {
                            arithmetic ? m_Assembler.asr(a64::x1, wide, *count - 1) : m_Assembler.lsr(a64::x1, wide, *count - 1);
                        }
                        else if (!arithmetic)
                        {
                            m_Assembler.mov(a64::x1, wide);
                        }
                    }
                    else
                    {
                        arithmetic ? m_Assembler.asr(a64::x1, wide, a64::x4) : m_Assembler.lsr(a64::x1, wide, a64::x4);
                    }
                    if (flags)
                    {
                        m_Assembler.and_(a64::w6, a64::w1, 1);
                        if (arithmetic)
                        {
                            m_Assembler.mov(a64::w7, 0);
                        }
                        else
                        {
                            m_Assembler.ubfx(a64::w7, operand, width - 1, 1);
                        }
                    }
                    arithmetic ? m_Assembler.asr(a64::x1, a64::x1, 1) : m_Assembler.lsr(a64::x1, a64::x1, 1);
                }
                write(target, a64::w1, width);
                if (parityLive())
                {
                    m_Assembler.mov(Parity, a64::w1);
                }
                if (conditionsLive())
                {
                    setConditions(a64::w1, width, a64::w6, a64::w7);
                }
                m_Assembler.bind(skip);
                return Outcome::Continue;
            }

            // ROL and ROR, on the value repeated across 32 bits, so that a 32-bit rotate
            // rotates it in its width. They write CF and OF only.
            Outcome rotate()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t width = target.size;
                const std::optional<std::uint32_t> count = shiftCount(m_Operands[1]);
                if (count == 0u)
                {
                    return Outcome::Continue;
                }
                Label skip = m_Assembler.new_label();
                const bool left = m_Instruction->mnemonic == ZYDIS_MNEMONIC_ROL;
                if (!count)
                {
                    canonicalize();
                    m_Assembler.cbz(a64::w3, skip);
                    if (left)
                    {
                        m_Assembler.neg(a64::w3, a64::w3);
                    }
                }
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                }
                const Gp operand = value(target, a64::w0, width);
                Gp repeated = operand;
                if (width != 32)
                {
                    m_Assembler.orr(a64::w1, operand, operand, a64::lsl(width));
                    if (width == 8)
                    {
                        m_Assembler.orr(a64::w1, a64::w1, a64::w1, a64::lsl(16));
                    }
                    repeated = a64::w1;
                }
                if (count)
                {
                    m_Assembler.ror(a64::w1, repeated, left ? (32 - *count) % 32 : *count);
                }
                else
                {
                    m_Assembler.ror(a64::w1, repeated, a64::w3);
                }
                write(target, a64::w1, width);
                if ((m_Live & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF)) != 0)
                {
                    if (left)
                    {
                        m_Assembler.and_(a64::w6, a64::w1, 1);
                        m_Assembler.ubfx(a64::w7, a64::w1, width - 1, 1);
                        m_Assembler.eor(a64::w7, a64::w7, a64::w6);
                    }
                    else
                    {
                        m_Assembler.ubfx(a64::w6, a64::w1, width - 1, 1);
                        m_Assembler.eor(a64::w7, a64::w1, a64::w1, a64::lsl(1));
                        m_Assembler.ubfx(a64::w7, a64::w7, width - 1, 1);
                    }
                    setCarryOverflow(a64::w6, a64::w7);
                }
                m_Assembler.bind(skip);
                return Outcome::Continue;
            }

            // SHLD and SHRD in 32 bits, through the two operands joined in 64.
            Outcome doubleShift()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                if (target.size != 32)
                {
                    return unsupported();
                }
                const std::optional<std::uint32_t> count = shiftCount(m_Operands[2]);
                if (count == 0u)
                {
                    return Outcome::Continue;
                }
                Label skip = m_Assembler.new_label();
                if (!count)
                {
                    canonicalize();
                    m_Assembler.cbz(a64::w3, skip);
                    m_Assembler.sub(a64::w4, a64::w3, 1);
                }
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                }
                const Gp operand = value(target, a64::w0, 32);
                if (operand != a64::w0)
                {
                    m_Assembler.mov(a64::w0, operand);
                }
                const Gp source = value(m_Operands[1], a64::w2, 32);
                if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_SHLD)
                {
                    // X1 = target:source, shifted left by count - 1: CF is its top bit, and
                    // the result the 32 bits below.
                    m_Assembler.lsl(a64::x1, a64::x0, 32);
                    m_Assembler.orr(a64::x1, a64::x1, source.x());
                    count ? m_Assembler.lsl(a64::x1, a64::x1, *count - 1) : m_Assembler.lsl(a64::x1, a64::x1, a64::x4);
                    m_Assembler.lsr(a64::x6, a64::x1, 63);
                    m_Assembler.lsr(a64::x1, a64::x1, 31);
                }
                else
                {
                    // X1 = source:target, shifted right by count - 1: CF is its low bit.
                    m_Assembler.lsl(a64::x1, source.x(), 32);
                    m_Assembler.orr(a64::x1, a64::x1, a64::x0);
                    count ? m_Assembler.lsr(a64::x1, a64::x1, *count - 1) : m_Assembler.lsr(a64::x1, a64::x1, a64::x4);
                    m_Assembler.and_(a64::x6, a64::x1, 1);
                    m_Assembler.lsr(a64::x1, a64::x1, 1);
                }
                m_Assembler.mov(a64::w1, a64::w1);
                write(target, a64::w1, 32);
                if (parityLive())
                {
                    m_Assembler.mov(Parity, a64::w1);
                }
                if (conditionsLive())
                {
                    // OF: whether the sign changed.
                    m_Assembler.eor(a64::w7, a64::w1, a64::w0);
                    m_Assembler.lsr(a64::w7, a64::w7, 31);
                    setConditions(a64::w1, 32, a64::w6, a64::w7);
                }
                m_Assembler.bind(skip);
                return Outcome::Continue;
            }

            // CF and OF from W5, set where the product did not fit; the rest are undefined.
            void setProductFlags()
            {
                if (!conditionsLive())
                {
                    return;
                }
                m_Assembler.cset(a64::w5, condition(CondCode::kNE));
                m_Assembler.lsl(a64::w6, a64::w5, C);
                m_Assembler.orr(a64::w6, a64::w6, a64::w5, a64::lsl(V));
                m_Assembler.msr(NZCV, a64::x6);
                m_CarryInverted = false;
            }

            // IMUL with two or three operands: the product's low half.
            Outcome multiply()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t width = target.size;
                const bool three = m_Instruction->operand_count_visible == 3;
                const ZydisDecodedOperand& source = m_Operands[1];
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp a = value(three ? source : target, a64::w0, width);
                const Gp b = value(three ? m_Operands[2] : source, a64::w1, width);
                if (width == 32)
                {
                    m_Assembler.smull(a64::x2, a, b);
                    write(target, a64::w2, 32);
                    if (conditionsLive())
                    {
                        m_Assembler.cmp(a64::x2, a64::w2, a64::sxtw(0));
                    }
                }
                else
                {
                    m_Assembler.sxth(a64::w0, a);
                    m_Assembler.sxth(a64::w1, b);
                    m_Assembler.mul(a64::w2, a64::w0, a64::w1);
                    write(target, a64::w2, 16);
                    if (conditionsLive())
                    {
                        m_Assembler.sxth(a64::w5, a64::w2);
                        m_Assembler.cmp(a64::w5, a64::w2);
                    }
                }
                setProductFlags();
                return Outcome::Continue;
            }

            // MUL and IMUL with one operand: the accumulator times it, into the accumulator
            // and, past 8 bits, EDX's part.
            Outcome widen(bool signedness)
            {
                const ZydisDecodedOperand& source = m_Operands[0];
                const std::uint32_t width = source.size;
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp factor = value(source, a64::w1, width);
                if (width == 32)
                {
                    signedness ? m_Assembler.smull(a64::x2, title(0), factor) : m_Assembler.umull(a64::x2, title(0), factor);
                    m_Assembler.mov(title(0), a64::w2);
                    m_Assembler.lsr(a64::x5, a64::x2, 32);
                    m_Assembler.mov(title(2), a64::w5);
                    if (conditionsLive())
                    {
                        signedness ? m_Assembler.cmp(a64::x2, a64::w2, a64::sxtw(0)) : m_Assembler.cmp(a64::w5, 0);
                    }
                    setProductFlags();
                    return Outcome::Continue;
                }
                if (signedness)
                {
                    width == 8 ? m_Assembler.sxtb(a64::w0, title(0)) : m_Assembler.sxth(a64::w0, title(0));
                    width == 8 ? m_Assembler.sxtb(a64::w1, factor) : m_Assembler.sxth(a64::w1, factor);
                }
                else
                {
                    width == 8 ? m_Assembler.uxtb(a64::w0, title(0)) : m_Assembler.uxth(a64::w0, title(0));
                    if (factor != a64::w1)
                    {
                        m_Assembler.mov(a64::w1, factor);
                    }
                }
                m_Assembler.mul(a64::w2, a64::w0, a64::w1);
                if (width == 8)
                {
                    m_Assembler.bfi(title(0), a64::w2, 0, 16);
                }
                else
                {
                    m_Assembler.bfi(title(0), a64::w2, 0, 16);
                    m_Assembler.lsr(a64::w5, a64::w2, 16);
                    m_Assembler.bfi(title(2), a64::w5, 0, 16);
                }
                if (conditionsLive())
                {
                    if (signedness)
                    {
                        // Whether the product's low half, sign-extended, is all of it.
                        width == 8 ? m_Assembler.sxtb(a64::w5, a64::w2) : m_Assembler.sxth(a64::w5, a64::w2);
                        width == 8 ? m_Assembler.sxth(a64::w6, a64::w2) : m_Assembler.mov(a64::w6, a64::w2);
                        m_Assembler.cmp(a64::w5, a64::w6);
                    }
                    else
                    {
                        m_Assembler.lsr(a64::w5, a64::w2, width);
                        m_Assembler.cmp(a64::w5, 0);
                    }
                }
                setProductFlags();
                return Outcome::Continue;
            }

            // DIV and IDIV: the accumulator and, past 8 bits, EDX's part, by the operand. A
            // zero divisor or a quotient past the width is the #DE fault, before anything
            // changes. The flags are undefined, and kept.
            Outcome divide(bool signedness)
            {
                const ZydisDecodedOperand& source = m_Operands[0];
                const std::uint32_t width = source.size;
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp divisor = value(source, a64::w2, width);
                const Label fault = cold(ColdKind::DivideError, m_Address);
                m_Assembler.cbz(divisor, fault);
                // X1 = the dividend, X2 the divisor, extended as the division takes them.
                if (width == 32)
                {
                    m_Assembler.lsl(a64::x1, title(2).x(), 32);
                    m_Assembler.orr(a64::x1, a64::x1, title(0).x());
                }
                else if (width == 16)
                {
                    m_Assembler.uxth(a64::w1, title(0));
                    m_Assembler.orr(a64::w1, a64::w1, title(2), a64::lsl(16));
                    if (signedness)
                    {
                        m_Assembler.sxtw(a64::x1, a64::w1);
                    }
                }
                else
                {
                    signedness ? m_Assembler.sxth(a64::x1, title(0)) : m_Assembler.uxth(a64::w1, title(0));
                }
                if (signedness)
                {
                    width == 32 ? m_Assembler.sxtw(a64::x2, divisor) : width == 16 ? m_Assembler.sxth(a64::x2, divisor)
                                                                                   : m_Assembler.sxtb(a64::x2, divisor);
                    m_Assembler.sdiv(a64::x3, a64::x1, a64::x2);
                    // The quotient must be its own low width bits, sign-extended.
                    width == 32 ? m_Assembler.sxtw(a64::x4, a64::w3) : width == 16 ? m_Assembler.sxth(a64::x4, a64::w3)
                                                                                   : m_Assembler.sxtb(a64::x4, a64::w3);
                    m_Assembler.sub(a64::x4, a64::x4, a64::x3);
                    m_Assembler.cbnz(a64::x4, fault);
                }
                else
                {
                    if (divisor != a64::w2)
                    {
                        m_Assembler.mov(a64::w2, divisor);
                    }
                    m_Assembler.udiv(a64::x3, a64::x1, a64::x2);
                    m_Assembler.lsr(a64::x4, a64::x3, width);
                    m_Assembler.cbnz(a64::x4, fault);
                }
                m_Assembler.msub(a64::x4, a64::x3, a64::x2, a64::x1);
                if (width == 8)
                {
                    m_Assembler.bfi(title(0), a64::w3, 0, 8);
                    m_Assembler.bfi(title(0), a64::w4, 8, 8);
                }
                else
                {
                    writeRegister(0, a64::w3, width);
                    writeRegister(2, a64::w4, width);
                }
                return Outcome::Continue;
            }

            // BT, BTS, BTR and BTC: CF is the bit; the rest are undefined, but ZF, which is
            // kept.
            Outcome bitTest()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& offset = m_Operands[1];
                const std::uint32_t width = target.size;
                const auto mnemonic = m_Instruction->mnemonic;
                const bool memory = target.type == ZYDIS_OPERAND_TYPE_MEMORY;
                // W6 = the bit's index in the operand.
                if (offset.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    m_Assembler.mov(a64::w6, static_cast<std::uint32_t>(offset.imm.value.u) & (width - 1));
                    if (memory)
                    {
                        address(target);
                    }
                }
                else
                {
                    const Gp bit = value(offset, a64::w6, width);
                    if (memory)
                    {
                        // A register offset reaches the bit string past the operand, signed.
                        address(target);
                        width == 32 ? m_Assembler.asr(a64::w5, bit, 5) : m_Assembler.sbfx(a64::w5, bit, 4, 12);
                        m_Assembler.add(a64::w17, a64::w17, a64::w5, a64::lsl(width == 32 ? 2 : 1));
                    }
                    m_Assembler.and_(a64::w6, bit, width - 1);
                }
                m_Assembler.mov(a64::w8, 1);
                m_Assembler.lsl(a64::w8, a64::w8, a64::w6);
                Gp current = a64::w0;
                if (memory && locked() && mnemonic != ZYDIS_MNEMONIC_BT)
                {
                    m_Assembler.mov(a64::w1, a64::w8);
                    m_Assembler.mvn(a64::w2, a64::w8);
                    atomic(mnemonic == ZYDIS_MNEMONIC_BTS ? Atomic::Or : mnemonic == ZYDIS_MNEMONIC_BTR ? Atomic::And
                                                                                                        : Atomic::Xor,
                           width, a64::w0, mnemonic == ZYDIS_MNEMONIC_BTR ? a64::w2 : a64::w1);
                    markWritten(a64::w17, width / 8);
                }
                else
                {
                    current = value(target, a64::w0, width);
                    if (mnemonic != ZYDIS_MNEMONIC_BT)
                    {
                        const Gp out = destination(target, a64::w2);
                        if (mnemonic == ZYDIS_MNEMONIC_BTS)
                        {
                            m_Assembler.orr(a64::w2, current, a64::w8);
                        }
                        else if (mnemonic == ZYDIS_MNEMONIC_BTR)
                        {
                            m_Assembler.bic(a64::w2, current, a64::w8);
                        }
                        else
                        {
                            m_Assembler.eor(a64::w2, current, a64::w8);
                        }
                        if (current == out)
                        {
                            // The bit is read from the old value, in W0.
                            m_Assembler.mov(a64::w0, current);
                            current = a64::w0;
                        }
                        write(target, a64::w2, width);
                    }
                }
                if (carryLive())
                {
                    m_Assembler.lsr(a64::w7, current, a64::w6);
                    setCarryFrom(a64::w7);
                }
                return Outcome::Continue;
            }

            // BSF and BSR: ZF is whether the operand is zero, which leaves the target as it
            // was; the rest are undefined.
            Outcome bitScan()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp operand = value(source, a64::w0, source.size);
                Label zero = m_Assembler.new_label();
                m_Assembler.tst(operand, operand);
                m_CarryInverted = false;
                m_Assembler.b(CondCode::kEQ, zero);
                if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_BSF)
                {
                    m_Assembler.rbit(a64::w1, operand);
                    m_Assembler.clz(a64::w1, a64::w1);
                }
                else
                {
                    m_Assembler.clz(a64::w1, operand);
                    m_Assembler.eor(a64::w1, a64::w1, 31);
                }
                write(target, a64::w1, target.size);
                m_Assembler.bind(zero);
                return Outcome::Continue;
            }

            Outcome setCondition()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const std::uint32_t code = m_Instruction->opcode & 0x0F;
                if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(target);
                }
                if (isParityCondition(code))
                {
                    oddParity(a64::w0);
                    m_Assembler.and_(a64::w0, a64::w0, 1);
                    if (code == 0xA)
                    {
                        m_Assembler.eor(a64::w0, a64::w0, 1);
                    }
                }
                else
                {
                    m_Assembler.cset(a64::w0, condition(conditionOf(code)));
                }
                write(target, a64::w0, 8);
                return Outcome::Continue;
            }

            Outcome conditionalMove()
            {
                const ZydisDecodedOperand& target = m_Operands[0];
                const ZydisDecodedOperand& source = m_Operands[1];
                const std::uint32_t width = target.size;
                const std::uint32_t code = m_Instruction->opcode & 0x0F;
                // The source is read whatever the condition, as the i386 reads it.
                if (source.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(source);
                }
                const Gp moved = value(source, a64::w1, width);
                if (isParityCondition(code))
                {
                    Label skip = m_Assembler.new_label();
                    oddParity(a64::w2);
                    code == 0xA ? m_Assembler.tbnz(a64::w2, 0, skip) : m_Assembler.tbz(a64::w2, 0, skip);
                    write(target, moved, width);
                    m_Assembler.bind(skip);
                    return Outcome::Continue;
                }
                const Gp current = value(target, a64::w0, width);
                const Gp out = destination(target, a64::w2);
                m_Assembler.csel(out, moved, current, condition(conditionOf(code)));
                write(target, out, width);
                return Outcome::Continue;
            }

            // XLAT: AL = the byte at EBX + AL.
            Outcome translateByte()
            {
                m_Assembler.add(a64::w17, title(3), title(0), a64::uxtb(0));
                const ZydisDecodedOperand* memory = nullptr;
                for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
                {
                    if (m_Operands[i].type == ZYDIS_OPERAND_TYPE_MEMORY)
                    {
                        memory = &m_Operands[i];
                    }
                }
                if (memory && memory->mem.segment == ZYDIS_REGISTER_FS)
                {
                    m_Assembler.ldr(a64::w16, contextField(offsetof(ThreadContext, KPCR)));
                    m_Assembler.add(a64::w17, a64::w17, a64::w16);
                }
                load(a64::w0, 8, false);
                m_Assembler.bfi(title(0), a64::w0, 0, 8);
                return Outcome::Continue;
            }

            // LAHF: AH = SF, ZF, AF, PF and CF, in EFLAGS' places.
            Outcome loadFlags()
            {
                canonicalize();
                m_Assembler.mov(a64::w0, 2);
                composeFlags(m_Assembler, a64::w0, a64::w0, a64::w1, a64::w2);
                m_Assembler.bfi(title(0), a64::w0, 8, 8);
                return Outcome::Continue;
            }

            // SAHF: SF, ZF, PF and CF from AH; OF is kept.
            Outcome storeFlags()
            {
                m_Assembler.ubfx(a64::w0, title(0), 8, 8);
                m_Assembler.mrs(a64::x1, NZCV);
                m_Assembler.and_(a64::w1, a64::w1, 1u << V);
                m_Assembler.ubfx(a64::w2, a64::w0, SF, 1);
                m_Assembler.orr(a64::w1, a64::w1, a64::w2, a64::lsl(N));
                m_Assembler.ubfx(a64::w2, a64::w0, ZF, 1);
                m_Assembler.orr(a64::w1, a64::w1, a64::w2, a64::lsl(Z));
                m_Assembler.ubfx(a64::w2, a64::w0, CF, 1);
                m_Assembler.orr(a64::w1, a64::w1, a64::w2, a64::lsl(C));
                m_Assembler.msr(NZCV, a64::x1);
                m_Assembler.ubfx(a64::w2, a64::w0, PF, 1);
                m_Assembler.eor(Parity, a64::w2, 1);
                m_CarryInverted = false;
                return Outcome::Continue;
            }

            Outcome setDirection(bool set)
            {
                m_Assembler.ldr(a64::w0, contextField(offsetof(ThreadContext, EFLAGS)));
                if (set)
                {
                    m_Assembler.orr(a64::w0, a64::w0, 1u << DF);
                }
                else
                {
                    m_Assembler.and_(a64::w0, a64::w0, ~(1u << DF));
                }
                m_Assembler.str(a64::w0, contextField(offsetof(ThreadContext, EFLAGS)));
                return Outcome::Continue;
            }

            // MOVS, STOS, LODS, CMPS and SCAS, repeated or not. The elements go unordered
            // among themselves, as the i386's fast strings do, between barriers.
            Outcome string()
            {
                const auto mnemonic = m_Instruction->mnemonic;
                const std::uint32_t width = m_Instruction->operand_width;
                const std::uint32_t size = width / 8;
                const bool compares = mnemonic == ZYDIS_MNEMONIC_CMPSB || mnemonic == ZYDIS_MNEMONIC_CMPSW || mnemonic == ZYDIS_MNEMONIC_CMPSD || mnemonic == ZYDIS_MNEMONIC_SCASB || mnemonic == ZYDIS_MNEMONIC_SCASW || mnemonic == ZYDIS_MNEMONIC_SCASD;
                const bool reads = mnemonic == ZYDIS_MNEMONIC_MOVSB || mnemonic == ZYDIS_MNEMONIC_MOVSW || mnemonic == ZYDIS_MNEMONIC_MOVSD || mnemonic == ZYDIS_MNEMONIC_LODSB || mnemonic == ZYDIS_MNEMONIC_LODSW || mnemonic == ZYDIS_MNEMONIC_LODSD || mnemonic == ZYDIS_MNEMONIC_CMPSB || mnemonic == ZYDIS_MNEMONIC_CMPSW || mnemonic == ZYDIS_MNEMONIC_CMPSD;
                const bool writes = mnemonic == ZYDIS_MNEMONIC_MOVSB || mnemonic == ZYDIS_MNEMONIC_MOVSW || mnemonic == ZYDIS_MNEMONIC_MOVSD || mnemonic == ZYDIS_MNEMONIC_STOSB || mnemonic == ZYDIS_MNEMONIC_STOSW || mnemonic == ZYDIS_MNEMONIC_STOSD;
                const bool loads = mnemonic == ZYDIS_MNEMONIC_LODSB || mnemonic == ZYDIS_MNEMONIC_LODSW || mnemonic == ZYDIS_MNEMONIC_LODSD;
                const bool scans = mnemonic == ZYDIS_MNEMONIC_SCASB || mnemonic == ZYDIS_MNEMONIC_SCASW || mnemonic == ZYDIS_MNEMONIC_SCASD;
                if (!compares && !writes && !loads)
                {
                    return unsupported();
                }
                const ZyanU64 attributes = m_Instruction->attributes;
                const bool repeated = (attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;
                const bool whileEqual = compares && (attributes & ZYDIS_ATTRIB_HAS_REPE) != 0;
                const bool whileDifferent = compares && (attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0;
                const Gp source = title(6);
                const Gp destination = title(7);
                const Gp count = title(1);

                // W13 = the step: the size, negative where DF is set.
                m_Assembler.ldr(a64::w16, contextField(offsetof(ThreadContext, EFLAGS)));
                m_Assembler.ubfx(a64::w16, a64::w16, DF, 1);
                m_Assembler.mov(a64::w13, size);
                m_Assembler.sub(a64::w13, a64::w13, a64::w16, a64::lsl(static_cast<std::uint32_t>(std::countr_zero(size)) + 1));
                if (compares)
                {
                    m_Live |= ConditionFlags | ParityFlag;
                }
                Label top = m_Assembler.new_label();
                Label done = m_Assembler.new_label();
                if (repeated)
                {
                    canonicalize();
                    m_Assembler.dmb(Imm(a64::Predicate::DB::kISH));
                    m_Assembler.bind(top);
                    m_Assembler.cbz(count, done);
                }
                if (reads)
                {
                    loadElement(a64::w0, titleMemory(source), width);
                }
                if (writes)
                {
                    storeElement(mnemonic == ZYDIS_MNEMONIC_STOSB || mnemonic == ZYDIS_MNEMONIC_STOSW || mnemonic == ZYDIS_MNEMONIC_STOSD ? title(0) : a64::w0, titleMemory(destination), width);
                    markWritten(destination, size);
                }
                if (loads)
                {
                    writeRegister(0, a64::w0, width);
                }
                if (compares)
                {
                    // CMPS compares the source with the destination, SCAS the accumulator.
                    const Gp lhs = scans ? accumulator(a64::w3, width) : a64::w0;
                    loadElement(a64::w1, titleMemory(destination), width);
                    arithmetic(Operation::Compare, width, a64::w2, lhs, a64::w1);
                }
                if (reads)
                {
                    m_Assembler.add(source, source, a64::w13);
                }
                if (writes || compares)
                {
                    m_Assembler.add(destination, destination, a64::w13);
                }
                if (repeated)
                {
                    m_Assembler.sub(count, count, 1);
                    // Each pass ends with the carry as it started.
                    canonicalize();
                    if (whileEqual)
                    {
                        m_Assembler.b(CondCode::kNE, done);
                    }
                    else if (whileDifferent)
                    {
                        m_Assembler.b(CondCode::kEQ, done);
                    }
                    m_Assembler.b(top);
                    m_Assembler.bind(done);
                    m_Assembler.dmb(Imm(a64::Predicate::DB::kISH));
                }
                return Outcome::Continue;
            }

            void loadElement(const Gp& out, const a64::Mem& memory, std::uint32_t width)
            {
                width == 8 ? m_Assembler.ldrb(out, memory) : width == 16 ? m_Assembler.ldrh(out, memory)
                                                                         : m_Assembler.ldr(out, memory);
            }

            void storeElement(const Gp& value, const a64::Mem& memory, std::uint32_t width)
            {
                width == 8 ? m_Assembler.strb(value, memory) : width == 16 ? m_Assembler.strh(value, memory)
                                                                           : m_Assembler.str(value, memory);
            }

            // Stack operations: ESP is W23, and the stack is the title's memory.

            static a64::Mem stackSlot()
            {
                return titleMemory(title(StackIndex));
            }

            void pushValue(const Gp& value)
            {
                m_Assembler.sub(title(StackIndex), title(StackIndex), 4);
                m_Assembler.str(value, stackSlot());
            }

            Outcome push()
            {
                if (m_Instruction->operand_width != 32)
                {
                    return unsupported();
                }
                const ZydisDecodedOperand& operand = m_Operands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value != ZYDIS_REGISTER_ESP)
                {
                    pushValue(titleGPR32(operand.reg.value));
                    return Outcome::Continue;
                }
                // Anything else is evaluated before ESP changes.
                if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(operand);
                }
                Gp loaded = value(operand, a64::w0, 32);
                if (loaded != a64::w0)
                {
                    m_Assembler.mov(a64::w0, loaded);
                }
                pushValue(a64::w0);
                return Outcome::Continue;
            }

            Outcome pop()
            {
                if (m_Instruction->operand_width != 32)
                {
                    return unsupported();
                }
                const ZydisDecodedOperand& operand = m_Operands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    if (operand.reg.value == ZYDIS_REGISTER_ESP)
                    {
                        m_Assembler.ldr(title(StackIndex), stackSlot());
                    }
                    else
                    {
                        m_Assembler.ldr(titleGPR32(operand.reg.value), stackSlot());
                        m_Assembler.add(title(StackIndex), title(StackIndex), 4);
                    }
                    return Outcome::Continue;
                }
                // A memory destination is addressed with the incremented ESP.
                m_Assembler.ldr(a64::w0, stackSlot());
                m_Assembler.add(title(StackIndex), title(StackIndex), 4);
                address(operand);
                write(operand, a64::w0, 32);
                return Outcome::Continue;
            }

            Outcome pushFlags()
            {
                canonicalize();
                m_Assembler.ldr(a64::w0, contextField(offsetof(ThreadContext, EFLAGS)));
                composeFlags(m_Assembler, a64::w0, a64::w0, a64::w1, a64::w2);
                pushValue(a64::w0);
                return Outcome::Continue;
            }

            Outcome popFlags()
            {
                m_Assembler.ldr(a64::w0, stackSlot());
                m_Assembler.add(title(StackIndex), title(StackIndex), 4);
                // Bit 1 is always set.
                m_Assembler.orr(a64::w0, a64::w0, 2);
                m_Assembler.str(a64::w0, contextField(offsetof(ThreadContext, EFLAGS)));
                decomposeFlags(m_Assembler, a64::w0, a64::w1, a64::w2);
                m_CarryInverted = false;
                return Outcome::Continue;
            }

            // EAX, ECX, EDX, EBX, the original ESP, EBP, ESI, EDI, from the top down.
            Outcome pushAll()
            {
                m_Assembler.mov(a64::w0, title(StackIndex));
                m_Assembler.sub(title(StackIndex), title(StackIndex), 32);
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    m_Assembler.add(a64::w17, title(StackIndex), 28 - i * 4);
                    m_Assembler.str(i == StackIndex ? a64::w0 : title(i), titleMemory(a64::w17));
                }
                return Outcome::Continue;
            }

            Outcome popAll()
            {
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    if (i != StackIndex)
                    {
                        m_Assembler.add(a64::w17, title(StackIndex), 28 - i * 4);
                        m_Assembler.ldr(title(i), titleMemory(a64::w17));
                    }
                }
                m_Assembler.add(title(StackIndex), title(StackIndex), 32);
                return Outcome::Continue;
            }

            std::optional<Address> branchTarget() const
            {
                ZyanU64 target = 0;
                if (m_Operands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(m_Instruction, &m_Operands[0], m_Address, &target)))
                {
                    return std::nullopt;
                }
                return static_cast<Address>(target);
            }

            Outcome conditionalBranch()
            {
                const std::optional<Address> target = branchTarget();
                if (!target)
                {
                    return unsupported();
                }
                Label taken = m_Assembler.new_label();
                const Gp count = title(1);
                switch (m_Instruction->mnemonic)
                {
                case ZYDIS_MNEMONIC_JECXZ:
                    m_Assembler.cbz(count, taken);
                    break;
                case ZYDIS_MNEMONIC_LOOP:
                case ZYDIS_MNEMONIC_LOOPE:
                case ZYDIS_MNEMONIC_LOOPNE: {
                    // LOOP leaves the flags alone.
                    Label done = m_Assembler.new_label();
                    m_Assembler.sub(count, count, 1);
                    if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_LOOP)
                    {
                        m_Assembler.cbnz(count, taken);
                        break;
                    }
                    m_Assembler.cbz(count, done);
                    m_Assembler.b(m_Instruction->mnemonic == ZYDIS_MNEMONIC_LOOPE ? CondCode::kEQ : CondCode::kNE, taken);
                    m_Assembler.bind(done);
                    break;
                }
                case ZYDIS_MNEMONIC_JCXZ:
                    return unsupported();
                default: {
                    // Jcc encodes its condition in the low opcode bits.
                    const std::uint32_t code = m_Instruction->opcode & 0x0F;
                    if (isParityCondition(code))
                    {
                        oddParity(a64::w16);
                        code == 0xA ? m_Assembler.tbz(a64::w16, 0, taken) : m_Assembler.tbnz(a64::w16, 0, taken);
                    }
                    else
                    {
                        m_Assembler.b(conditionOf(code), taken);
                    }
                    break;
                }
                }
                // Both ways leave from how the carry is kept at the branch.
                const bool carry = m_CarryInverted;
                linkableExit(m_Next);
                m_CarryInverted = carry;
                m_Assembler.bind(taken);
                linkableExit(*target);
                return Outcome::EndBlock;
            }

            Outcome jump()
            {
                if (const std::optional<Address> target = branchTarget())
                {
                    linkableExit(*target);
                    return Outcome::EndBlock;
                }
                loadTarget();
                canonicalize();
                indirectExit();
                return Outcome::EndBlock;
            }

            // W15 = the first operand's value, the target of an indirect branch.
            void loadTarget()
            {
                const ZydisDecodedOperand& operand = m_Operands[0];
                if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    address(operand);
                }
                const Gp loaded = value(operand, Target, 32);
                if (loaded != Target)
                {
                    m_Assembler.mov(Target, loaded);
                }
            }

            // A host call too, so that the title's return is a host return, which the
            // processor predicts: BL to code that pushes the return frame and goes on to the
            // callee, through a linkable jump or the table. The block goes on after it,
            // where the return lands: see returnCheck.
            Outcome call()
            {
                const std::optional<Address> target = branchTarget();
                // An indirect target is evaluated before the return address is pushed.
                if (!target)
                {
                    loadTarget();
                }
                m_Assembler.mov(a64::w16, m_Next);
                pushValue(a64::w16);
                // A call to the next instruction, which pops its own address rather than
                // returning, only pushes it.
                if (target == m_Next)
                {
                    return Outcome::Continue;
                }
                canonicalize();
                if (!target)
                {
                    lookUp();
                }
                m_Assembler.bl(target ? cold(ColdKind::Call, *target) : indirectCall());
                returnCheck();
                return Outcome::Continue;
            }

            // Where a call returns, with the title address the return came back to in W15: on
            // in the block where it is the one after the call, else to what the table has
            // for it. The value it is checked against is a literal, which retiring the block
            // replaces. The flags are the callee's, and stay.
            void returnCheck()
            {
                const SpanScope scope(*this, CodePart::ReturnCheck);
                Label literal = m_Assembler.new_label();
                m_Literals.push_back({ literal, m_Next, true });
                m_Assembler.ldr(a64::w16, a64::ptr(literal));
                m_Assembler.sub(a64::w16, Target, a64::w16);
                m_Assembler.cbnz(a64::w16, cold(ColdKind::ReturnMiss));
            }

            // Returns as the host does, to the return check of the call that made the return
            // frame, or to the sentinel, with the return address in W15.
            Outcome ret()
            {
                const std::uint32_t release = m_Instruction->operand_count_visible > 0 ? static_cast<std::uint32_t>(m_Operands[0].imm.value.u & 0xFFFF) : 0;
                m_Assembler.ldr(Target, stackSlot());
                addImmediate(title(StackIndex), title(StackIndex), 4 + release);
                canonicalize();
                m_Assembler.ldr(a64::x30, a64::ptr_post(a64::sp, 16));
                m_Assembler.ret(a64::x30);
                return Outcome::EndBlock;
            }

            // Records the code emitted while it lives as a span of part.
            class SpanScope
            {
            public:
                SpanScope(BlockBuilder& builder, CodePart part) noexcept :
                    m_Builder(builder),
                    m_Start(builder.m_Assembler.offset()),
                    m_Part(part)
                {
                }

                ~SpanScope()
                {
                    const std::size_t end = m_Builder.m_Assembler.offset();
                    if (m_Builder.m_Spans && end > m_Start)
                    {
                        m_Builder.m_Spans->push_back({ static_cast<std::uint32_t>(m_Start - IndirectEntrySize), static_cast<std::uint32_t>(end - IndirectEntrySize), m_Part });
                    }
                }

                SpanScope(const SpanScope&) = delete;
                SpanScope& operator=(const SpanScope&) = delete;

            private:
                BlockBuilder& m_Builder;
                std::size_t m_Start;
                CodePart m_Part;
            };

            a64::Assembler& m_Assembler;
            void* m_ExitStub;
            const HostFeatures& m_Features;
            std::vector<CodeSpan>* m_Spans;
            std::vector<ColdPath> m_Cold;
            std::vector<Literal> m_Literals;
            Label m_IndirectCall;
            // Whether C holds the title's CF inverted, as subtractions leave it.
            bool m_CarryInverted = false;
            ZydisAccessedFlagsMask m_Live = ArithmeticFlags;
            const ZydisDecodedInstruction* m_Instruction = nullptr;
            const ZydisDecodedOperand* m_Operands = nullptr;
            Address m_Address = 0;
            Address m_Next = 0;
        };

        // The code before the block's own, IndirectEntrySize bytes long: the indirect entry,
        // which falls through to the block's code where W15 is entry, after the code that
        // leaves through the context's IndirectMiss where it is not. Neither touches the
        // flags. Returns the entry's offset. Bytes not run are BRK.
        std::size_t emitIndirectEntry(a64::Assembler& assembler, Address entry)
        {
            constexpr std::size_t Check = IndirectEntrySize - 16;
            const std::size_t start = assembler.offset();
            while (assembler.offset() - start < Check - 8)
            {
                assembler.brk(Imm(0));
            }
            Label miss = assembler.new_label();
            assembler.bind(miss);
            assembler.ldr(a64::x16, contextField(offsetof(ThreadContext, IndirectMiss)));
            assembler.br(a64::x16);
            assembler.movz(a64::w16, entry & 0xFFFF);
            assembler.movk(a64::w16, entry >> 16, a64::lsl(16));
            assembler.sub(a64::w16, Target, a64::w16);
            assembler.cbnz(a64::w16, miss);
            return Check;
        }

        // The block's instructions, decoded, reused by each thread's translations.
        thread_local std::vector<DecodedInstruction> s_Decoded;
    }

    Result<std::optional<TranslatedBlock>> Translator::translateCall(Address entry) const
    {
        CodeHolder code;
        code.init(m_Runtime.environment());
        a64::Assembler assembler(&code);
        const std::size_t check = emitIndirectEntry(assembler, entry);
        assembler.mov(a64::w16, entry);
        assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
        assembler.b(Imm(reinterpret_cast<std::uint64_t>(m_CallStub)));
        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the call at {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = { { 0u, entry } }, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false };
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        m_Log.print(LogCategory::Translation, "call 0x{:08X} → {:#x}", entry, block.HostStart);
        return block;
    }

    Result<std::optional<TranslatedBlock>> Translator::translate(Address entry, const TranslationOptions& options) const
    {
        if (!options.Bypass && m_Bindings.contains(entry))
        {
            return translateCall(entry);
        }
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        std::vector<DecodedInstruction>& decoded = s_Decoded;
        const BlockEnd end = decode(entry, decoded);
        const std::vector<ZydisAccessedFlagsMask> live = flagsLiveAfter(decoded);
        // Translation rules are x86-64 code; this host translates without them.
        static_cast<void>(m_Rules);

        CodeHolder code;
        code.init(m_Runtime.environment());
        a64::Assembler assembler(&code);
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = options.Bypass };
        BlockBuilder builder(assembler, m_ExitStub, m_Features, m_RecordSpans.load(std::memory_order_relaxed) ? &block.Spans : nullptr);
        const std::size_t check = emitIndirectEntry(assembler, entry);

        const auto begin = [&](Address address, bool watched, std::optional<Address> hookedNext)
        {
            const auto offset = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
            block.Instructions.emplace_back(offset, address);
            if (hookedNext || watched)
            {
                // Host code may read the flags there.
                builder.canonicalize();
            }
            if (hookedNext)
            {
                // To the hook stub, with where the hooks are and where to come back.
                Label resume = assembler.new_label();
                assembler.mov(a64::w16, address);
                assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
                assembler.mov(a64::w16, *hookedNext);
                assembler.str(a64::w16, contextField(offsetof(ThreadContext, HookNext)));
                assembler.adr(a64::x16, resume);
                assembler.str(a64::x16, contextField(offsetof(ThreadContext, HookResume)));
                assembler.b(Imm(reinterpret_cast<std::uint64_t>(m_HookStub)));
                assembler.bind(resume);
            }
            if (watched)
            {
                assembler.embed_uint32(Nop);
                block.PatchPoints.emplace_back(offset, address);
            }
        };
        bool ended = false;
        for (std::uint32_t index = 0; index < decoded.size() && !ended; index++)
        {
            const DecodedInstruction& instruction = decoded[index];
            const std::optional<Address> hookedNext = instruction.Hooked ? std::optional<Address>(instruction.next()) : std::nullopt;
            begin(instruction.Address, instruction.Watched, hookedNext);
            ended = builder.translate(instruction, live[index]) == Outcome::EndBlock;
        }
        if (!ended)
        {
            if (end.Undecodable)
            {
                begin(end.Address, m_Watches.contains(end.Address), std::nullopt);
                builder.stop(StopReason::UndecodableInstruction, end.Address);
            }
            else
            {
                builder.linkableExit(end.Address);
            }
        }
        builder.finish();

        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        for (const Label& label : builder.returnChecks())
        {
            block.ReturnChecks.push_back({ static_cast<std::uint32_t>(code.label_offset_from_base(label) - IndirectEntrySize), Nowhere });
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        m_Log.print(LogCategory::Translation, "0x{:08X} → {:#x}, {} instructions, {} bytes", entry, block.HostStart, block.Instructions.size(), block.HostSize);
        return block;
    }
}
