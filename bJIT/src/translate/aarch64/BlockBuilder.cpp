#include "translate/aarch64/BlockBuilder.hpp"

#include "translate/aarch64/Flags.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <vector>

namespace bjit::aarch64translation
{
    using namespace aarch64regs;

    a64::Mem contextField(std::size_t offset)
    {
        return a64::ptr(Context, static_cast<std::int32_t>(offset));
    }

    void branchToStub(a64::Assembler& assembler, std::size_t offset)
    {
        assembler.ldr(a64::x17, contextField(offset));
        assembler.br(a64::x17);
    }

    Imm condition(CondCode code)
    {
        return Imm(static_cast<std::uint32_t>(code));
    }

    std::optional<GuestRegister> guestRegister(ZydisRegister reg)
    {
        if (reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI)
        {
            return GuestRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX), 0, 32 };
        }
        if (reg >= ZYDIS_REGISTER_AX && reg <= ZYDIS_REGISTER_DI)
        {
            return GuestRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AX), 0, 16 };
        }
        if (reg >= ZYDIS_REGISTER_AL && reg <= ZYDIS_REGISTER_BL)
        {
            return GuestRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AL), 0, 8 };
        }
        if (reg >= ZYDIS_REGISTER_AH && reg <= ZYDIS_REGISTER_BH)
        {
            return GuestRegister{ static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AH), 8, 8 };
        }
        return std::nullopt;
    }

    bool isGuestGPR32(ZydisRegister reg)
    {
        return reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_EDI;
    }

    Gp guestGPR32(ZydisRegister reg)
    {
        return guest(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_EAX));
    }

    std::uint32_t widthMask(std::uint32_t width)
    {
        return width == 32 ? 0xFFFFFFFFu : (1u << width) - 1;
    }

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

    Outcome BlockBuilder::translate(const DecodedInstruction& decoded, ZydisAccessedFlagsMask liveAfter)
    {
        const ZydisDecodedInstruction& instruction = decoded.Instruction;
        m_Instruction = &instruction;
        m_Operands = decoded.Operands.data();
        m_Address = decoded.Address;
        m_Next = decoded.next();
        m_Live = liveAfter;

        // Guests run at ring 0 and write back the CPU's caches before a device reads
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
        if (instruction.meta.isa_ext == ZYDIS_ISA_EXT_X87)
        {
            return x87();
        }
        if (usesVectorRegisters())
        {
            return vector();
        }
        switch (instruction.mnemonic)
        {
        // SSE and MMX without XMM or MMX operands.
        case ZYDIS_MNEMONIC_CVTSS2SI:
        case ZYDIS_MNEMONIC_CVTTSS2SI:
        case ZYDIS_MNEMONIC_LDMXCSR:
        case ZYDIS_MNEMONIC_STMXCSR:
        case ZYDIS_MNEMONIC_EMMS:
            return vector();
        default:
            break;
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
        case ZYDIS_MNEMONIC_RCL:
        case ZYDIS_MNEMONIC_RCR:
            return rotateThroughCarry();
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
            m_Assembler.rev(guestGPR32(m_Operands[0].reg.value), guestGPR32(m_Operands[0].reg.value));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CBW:
            m_Assembler.sxtb(a64::w0, guest(0));
            m_Assembler.bfi(guest(0), a64::w0, 0, 16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CWDE:
            m_Assembler.sxth(guest(0), guest(0));
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CWD:
            m_Assembler.sxth(a64::w0, guest(0));
            m_Assembler.asr(a64::w0, a64::w0, 16);
            m_Assembler.bfi(guest(2), a64::w0, 0, 16);
            return Outcome::Continue;
        case ZYDIS_MNEMONIC_CDQ:
            m_Assembler.asr(guest(2), guest(0), 31);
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
            m_Assembler.mov(guest(StackIndex), guest(FrameIndex));
            m_Assembler.ldr(guest(FrameIndex), stackSlot());
            m_Assembler.add(guest(StackIndex), guest(StackIndex), 4);
            return Outcome::Continue;
        default:
            return unsupported();
        }
    }

    void BlockBuilder::exitTo(Address address)
    {
        setCarry(false);
        m_Assembler.mov(a64::w16, address);
        m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
        branchToStub(m_Assembler, offsetof(ThreadContext, ExitStub));
    }

    void BlockBuilder::linkableExit(Address address)
    {
        setCarry(false);
        linkableJump(address);
    }

    void BlockBuilder::stop(StopReason reason, Address address)
    {
        m_Assembler.mov(a64::w16, static_cast<std::uint32_t>(reason));
        m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, Stop)));
        exitTo(address);
    }

    void BlockBuilder::canonicalize()
    {
        setCarry(false);
    }

    void BlockBuilder::finish()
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
                // The return frame is dropped with the others.
                linkableJump(cold.Target);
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

    std::vector<Label> BlockBuilder::returnChecks() const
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

    Label BlockBuilder::cold(ColdKind kind, Address target)
    {
        Label label = m_Assembler.new_label();
        m_Cold.push_back({ label, kind, target, m_CarryInverted });
        return label;
    }

    Label BlockBuilder::indirectCall()
    {
        if (!m_IndirectCall.is_valid())
        {
            m_IndirectCall = cold(ColdKind::IndirectCall);
        }
        return m_IndirectCall;
    }

    void BlockBuilder::linkableJump(Address address)
    {
        // The literal, 12 bytes after the jump, is 8-aligned, so that one store replaces it:
        // blocks start 8-aligned.
        if (m_Assembler.offset() % 8 != 4)
        {
            m_Assembler.embed_uint32(Nop);
        }
        Label jump = m_Assembler.new_label();
        Label literal = m_Assembler.new_label();
        Label unlinked = m_Assembler.new_label();
        m_Assembler.bind(jump);
        m_Assembler.b(unlinked);
        m_Assembler.ldr(a64::x17, a64::ptr(literal));
        m_Assembler.br(a64::x17);
        m_Assembler.bind(literal);
        m_Assembler.embed_uint64(0);
        m_Assembler.bind(unlinked);
        m_Assembler.mov(a64::w16, address);
        m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
        m_Assembler.adr(a64::x16, jump);
        m_Assembler.str(a64::x16, contextField(offsetof(ThreadContext, ExitLink)));
        branchToStub(m_Assembler, offsetof(ThreadContext, ExitStub));
    }

    void BlockBuilder::lookUp()
    {
        const SpanScope scope(*this, CodePart::IndirectLookup);
        m_Assembler.ldr(a64::x16, contextField(offsetof(ThreadContext, IndirectTable)));
        static_assert(BlockLinker::IndirectIndexBits == 16);
        m_Assembler.uxth(a64::w17, Target);
        m_Assembler.ldr(a64::x16, a64::ptr(a64::x16, a64::x17, a64::lsl(3)));
    }

    void BlockBuilder::indirectExit()
    {
        lookUp();
        m_Assembler.br(a64::x16);
    }

    Outcome BlockBuilder::unsupported()
    {
        stop(StopReason::UnsupportedInstruction, m_Address);
        return Outcome::EndBlock;
    }

    Outcome BlockBuilder::readTimeStampCounter()
    {
        m_Assembler.mov(a64::w16, static_cast<std::uint32_t>(ServiceRequest::ReadTimeStampCounter));
        m_Assembler.str(a64::w16, contextField(offsetof(ThreadContext, Service)));
        exitTo(m_Next);
        return Outcome::EndBlock;
    }

    bool BlockBuilder::operandsSupported() const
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
                if (visible && !guestRegister(operand.reg.value) && !isVectorRegister(operand.reg.value))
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
                if ((base != ZYDIS_REGISTER_NONE && !isGuestGPR32(base)) || (index != ZYDIS_REGISTER_NONE && !isGuestGPR32(index)))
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

    bool BlockBuilder::usesVectorRegisters() const
    {
        for (std::uint8_t i = 0; i < m_Instruction->operand_count_visible; i++)
        {
            if (m_Operands[i].type == ZYDIS_OPERAND_TYPE_REGISTER && isVectorRegister(m_Operands[i].reg.value))
            {
                return true;
            }
        }
        return false;
    }

    bool BlockBuilder::conditionsLive() const
    {
        return (m_Live & ConditionFlags) != 0;
    }

    bool BlockBuilder::parityLive() const
    {
        return (m_Live & ParityFlag) != 0;
    }

    bool BlockBuilder::carryLive() const
    {
        return (m_Live & CarryFlag) != 0;
    }

    void BlockBuilder::setCarry(bool inverted)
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

    CondCode BlockBuilder::conditionOf(std::uint32_t code)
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

    bool BlockBuilder::isParityCondition(std::uint32_t code)
    {
        return code == 0xA || code == 0xB;
    }

    void BlockBuilder::oddParity(const Gp& out)
    {
        m_Assembler.eor(out, Parity, Parity, a64::lsr(4));
        m_Assembler.eor(out, out, out, a64::lsr(2));
        m_Assembler.eor(out, out, out, a64::lsr(1));
    }

    void BlockBuilder::address(const ZydisDecodedOperand& operand, bool segment)
    {
        const ZydisRegister base = operand.mem.base;
        const ZydisRegister index = operand.mem.index;
        auto displacement = static_cast<std::int64_t>(static_cast<std::int32_t>(operand.mem.disp.value));
        const std::uint32_t shift = static_cast<std::uint32_t>(std::countr_zero(static_cast<std::uint32_t>(std::max<std::uint8_t>(operand.mem.scale, 1))));
        const Gp out = a64::w17;
        if (base != ZYDIS_REGISTER_NONE && index != ZYDIS_REGISTER_NONE)
        {
            m_Assembler.add(out, guestGPR32(base), guestGPR32(index), a64::lsl(shift));
            addImmediate(out, out, displacement);
        }
        else if (base != ZYDIS_REGISTER_NONE)
        {
            addImmediate(out, guestGPR32(base), displacement);
        }
        else if (index != ZYDIS_REGISTER_NONE)
        {
            m_Assembler.lsl(out, guestGPR32(index), shift);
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

    void BlockBuilder::addImmediate(const Gp& out, const Gp& in, std::int64_t value)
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

    bool BlockBuilder::relaxed(const ZydisDecodedOperand& operand)
    {
        return operand.mem.segment != ZYDIS_REGISTER_FS && (operand.mem.base == ZYDIS_REGISTER_ESP || operand.mem.base == ZYDIS_REGISTER_EBP);
    }

    a64::Mem BlockBuilder::guestMemory(const Gp& address)
    {
        return a64::ptr(Base, address, a64::uxtw(0));
    }

    void BlockBuilder::load(const Gp& out, std::uint32_t width, bool unordered)
    {
        const a64::Mem memory = guestMemory(a64::w17);
        width == 8 ? m_Assembler.ldrb(out, memory) : width == 16 ? m_Assembler.ldrh(out, memory)
                                                                 : m_Assembler.ldr(out, memory);
        if (!unordered)
        {
            m_Assembler.dmb(Imm(a64::Predicate::DB::kISHLD));
        }
    }

    void BlockBuilder::store(const Gp& value, std::uint32_t width, bool unordered)
    {
        if (!unordered)
        {
            m_Assembler.dmb(Imm(a64::Predicate::DB::kISHST));
        }
        const a64::Mem memory = guestMemory(a64::w17);
        width == 8 ? m_Assembler.strb(value, memory) : width == 16 ? m_Assembler.strh(value, memory)
                                                                   : m_Assembler.str(value, memory);
    }

    void BlockBuilder::markWritten(const Gp& address, std::uint32_t size)
    {
        const SpanScope scope(*this, CodePart::WriteMarks);
        m_Assembler.mov(a64::w8, GuestWrites::Written);
        m_Assembler.lsr(a64::w16, address, GuestWrites::PageShift);
        m_Assembler.add(a64::x16, Marks, a64::w16, a64::uxtw(0));
        m_Assembler.stlrb(a64::w8, a64::ptr(a64::x16));
        if (size > 1)
        {
            m_Assembler.add(a64::w16, address, size - 1);
            m_Assembler.lsr(a64::w16, a64::w16, GuestWrites::PageShift);
            m_Assembler.add(a64::x16, Marks, a64::w16, a64::uxtw(0));
            m_Assembler.stlrb(a64::w8, a64::ptr(a64::x16));
        }
    }

    Gp BlockBuilder::value(const ZydisDecodedOperand& operand, const Gp& scratch, std::uint32_t width)
    {
        switch (operand.type)
        {
        case ZYDIS_OPERAND_TYPE_IMMEDIATE:
            m_Assembler.mov(scratch, static_cast<std::uint32_t>(operand.imm.value.u) & widthMask(width));
            return scratch;
        case ZYDIS_OPERAND_TYPE_REGISTER: {
            const GuestRegister reg = *guestRegister(operand.reg.value);
            const Gp host = guest(reg.Index);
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

    Gp BlockBuilder::destination(const ZydisDecodedOperand& operand, const Gp& scratch)
    {
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && isGuestGPR32(operand.reg.value))
        {
            return guestGPR32(operand.reg.value);
        }
        return scratch;
    }

    void BlockBuilder::write(const ZydisDecodedOperand& operand, const Gp& value, std::uint32_t width)
    {
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
        {
            const GuestRegister reg = *guestRegister(operand.reg.value);
            const Gp host = guest(reg.Index);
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

    void BlockBuilder::writeRegister(std::uint32_t index, const Gp& value, std::uint32_t width, std::uint32_t shift)
    {
        if (width == 32)
        {
            if (guest(index) != value)
            {
                m_Assembler.mov(guest(index), value);
            }
            return;
        }
        m_Assembler.bfi(guest(index), value, shift, width);
    }

    Gp BlockBuilder::accumulator(const Gp& scratch, std::uint32_t width)
    {
        if (width == 32)
        {
            return guest(0);
        }
        width == 8 ? m_Assembler.uxtb(scratch, guest(0)) : m_Assembler.uxth(scratch, guest(0));
        return scratch;
    }

    bool BlockBuilder::locked() const
    {
        return (m_Instruction->attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    }

    void BlockBuilder::arithmetic(Operation operation, std::uint32_t width, const Gp& out, const Gp& lhs, const Gp& rhs)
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
        // Narrow operations set the flags in the top bits, where aarch64 sets them for the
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

    void BlockBuilder::narrowCarry(Operation operation, std::uint32_t width, const Gp& out, const Gp& lhs, const Gp& rhs)
    {
        // C is the guest's CF, or for SBB its inverse, as SBC takes it.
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

    void BlockBuilder::setConditions(const Gp& result, std::uint32_t width, const Gp& carry, const Gp& overflow)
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

    void BlockBuilder::setCarryOverflow(const Gp& carry, const Gp& overflow)
    {
        m_Assembler.mrs(a64::x10, NZCV);
        m_Assembler.bfi(a64::x10, carry.x(), C, 1);
        m_Assembler.bfi(a64::x10, overflow.x(), V, 1);
        m_Assembler.msr(NZCV, a64::x10);
        m_CarryInverted = false;
    }

    void BlockBuilder::setCarryFrom(const Gp& carry)
    {
        m_Assembler.mrs(a64::x10, NZCV);
        m_Assembler.bfi(a64::x10, carry.x(), C, 1);
        m_Assembler.msr(NZCV, a64::x10);
        m_CarryInverted = false;
    }

    void BlockBuilder::setCarryFlag(bool set)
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

    void BlockBuilder::atomic(Atomic kind, std::uint32_t width, const Gp& old, const Gp& operand)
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

    void BlockBuilder::atomicCompareExchange(std::uint32_t width, const Gp& old, const Gp& expected, const Gp& desired)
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

    std::optional<Atomic> BlockBuilder::atomicOf(Operation operation)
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

    Outcome BlockBuilder::binary(Operation operation)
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

    Outcome BlockBuilder::increment(Operation operation)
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

    Outcome BlockBuilder::negate()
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

    Outcome BlockBuilder::complement()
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

    Outcome BlockBuilder::move()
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

    Outcome BlockBuilder::extend()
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

    Outcome BlockBuilder::loadAddress()
    {
        const ZydisDecodedOperand& target = m_Operands[0];
        address(m_Operands[1], false);
        write(target, a64::w17, target.size);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::exchange()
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

    Outcome BlockBuilder::exchangeAdd()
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

    Outcome BlockBuilder::compareExchange()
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

    std::optional<std::uint32_t> BlockBuilder::shiftCount(const ZydisDecodedOperand& count)
    {
        if (count.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            return static_cast<std::uint32_t>(count.imm.value.u & 31);
        }
        m_Assembler.and_(a64::w3, guest(1), 31);
        return std::nullopt;
    }

    Outcome BlockBuilder::shift()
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

    Outcome BlockBuilder::rotate()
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

    Outcome BlockBuilder::rotateThroughCarry()
    {
        const ZydisDecodedOperand& target = m_Operands[0];
        const std::uint32_t width = target.size;
        const std::uint32_t span = width + 1;
        const bool left = m_Instruction->mnemonic == ZYDIS_MNEMONIC_RCL;
        const std::optional<std::uint32_t> masked = shiftCount(m_Operands[1]);
        if (masked == 0u)
        {
            return Outcome::Continue;
        }
        // The operand and CF rotate together, width + 1 bits in X2; RCR by n is RCL by
        // span - n. The count is in X4.
        canonicalize();
        Label skip = m_Assembler.new_label();
        if (masked)
        {
            const std::uint32_t count = *masked % span;
            m_Assembler.mov(a64::w4, left ? count : (span - count) % span);
        }
        else
        {
            m_Assembler.cbz(a64::w3, skip);
            if (width != 32)
            {
                m_Assembler.mov(a64::w5, span);
                m_Assembler.udiv(a64::w4, a64::w3, a64::w5);
                m_Assembler.msub(a64::w4, a64::w4, a64::w5, a64::w3);
            }
            else
            {
                m_Assembler.mov(a64::w4, a64::w3);
            }
            if (!left)
            {
                m_Assembler.mov(a64::w5, span);
                m_Assembler.sub(a64::w4, a64::w5, a64::w4);
            }
        }
        if (target.type == ZYDIS_OPERAND_TYPE_MEMORY)
        {
            address(target);
        }
        const Gp operand = value(target, a64::w0, width);
        m_Assembler.cset(a64::w1, condition(CondCode::kCS));
        m_Assembler.orr(a64::x2, operand.x(), a64::x1, a64::lsl(width));
        m_Assembler.lsl(a64::x5, a64::x2, a64::x4);
        m_Assembler.mov(a64::w6, span);
        m_Assembler.sub(a64::w6, a64::w6, a64::w4);
        m_Assembler.lsr(a64::x6, a64::x2, a64::x6);
        m_Assembler.orr(a64::x5, a64::x5, a64::x6);
        write(target, a64::w5, width);
        if ((m_Live & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF)) != 0)
        {
            // CF is the bit past the operand. OF, defined for a count of one, is for RCL the
            // operand's top bit XOR CF, and for RCR the XOR of the operand's top two bits.
            m_Assembler.ubfx(a64::x6, a64::x5, width, 1);
            m_Assembler.eor(a64::x7, a64::x5, a64::x5, a64::lsr(1));
            m_Assembler.ubfx(a64::x7, a64::x7, left ? width - 1 : width - 2, 1);
            setCarryOverflow(a64::w6, a64::w7);
        }
        m_Assembler.bind(skip);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::doubleShift()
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

    void BlockBuilder::setProductFlags()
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

    Outcome BlockBuilder::multiply()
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

    Outcome BlockBuilder::widen(bool signedness)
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
            signedness ? m_Assembler.smull(a64::x2, guest(0), factor) : m_Assembler.umull(a64::x2, guest(0), factor);
            m_Assembler.mov(guest(0), a64::w2);
            m_Assembler.lsr(a64::x5, a64::x2, 32);
            m_Assembler.mov(guest(2), a64::w5);
            if (conditionsLive())
            {
                signedness ? m_Assembler.cmp(a64::x2, a64::w2, a64::sxtw(0)) : m_Assembler.cmp(a64::w5, 0);
            }
            setProductFlags();
            return Outcome::Continue;
        }
        if (signedness)
        {
            width == 8 ? m_Assembler.sxtb(a64::w0, guest(0)) : m_Assembler.sxth(a64::w0, guest(0));
            width == 8 ? m_Assembler.sxtb(a64::w1, factor) : m_Assembler.sxth(a64::w1, factor);
        }
        else
        {
            width == 8 ? m_Assembler.uxtb(a64::w0, guest(0)) : m_Assembler.uxth(a64::w0, guest(0));
            if (factor != a64::w1)
            {
                m_Assembler.mov(a64::w1, factor);
            }
        }
        m_Assembler.mul(a64::w2, a64::w0, a64::w1);
        if (width == 8)
        {
            m_Assembler.bfi(guest(0), a64::w2, 0, 16);
        }
        else
        {
            m_Assembler.bfi(guest(0), a64::w2, 0, 16);
            m_Assembler.lsr(a64::w5, a64::w2, 16);
            m_Assembler.bfi(guest(2), a64::w5, 0, 16);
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

    Outcome BlockBuilder::divide(bool signedness)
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
            m_Assembler.lsl(a64::x1, guest(2).x(), 32);
            m_Assembler.orr(a64::x1, a64::x1, guest(0).x());
        }
        else if (width == 16)
        {
            m_Assembler.uxth(a64::w1, guest(0));
            m_Assembler.orr(a64::w1, a64::w1, guest(2), a64::lsl(16));
            if (signedness)
            {
                m_Assembler.sxtw(a64::x1, a64::w1);
            }
        }
        else
        {
            signedness ? m_Assembler.sxth(a64::x1, guest(0)) : m_Assembler.uxth(a64::w1, guest(0));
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
            m_Assembler.bfi(guest(0), a64::w3, 0, 8);
            m_Assembler.bfi(guest(0), a64::w4, 8, 8);
        }
        else
        {
            writeRegister(0, a64::w3, width);
            writeRegister(2, a64::w4, width);
        }
        return Outcome::Continue;
    }

    Outcome BlockBuilder::bitTest()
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

    Outcome BlockBuilder::bitScan()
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

    Outcome BlockBuilder::setCondition()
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

    Outcome BlockBuilder::conditionalMove()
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

    Outcome BlockBuilder::translateByte()
    {
        m_Assembler.add(a64::w17, guest(3), guest(0), a64::uxtb(0));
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
        m_Assembler.bfi(guest(0), a64::w0, 0, 8);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::loadFlags()
    {
        canonicalize();
        m_Assembler.mov(a64::w0, 2);
        composeFlags(m_Assembler, a64::w0, a64::w0, a64::w1, a64::w2);
        m_Assembler.bfi(guest(0), a64::w0, 8, 8);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::storeFlags()
    {
        m_Assembler.ubfx(a64::w0, guest(0), 8, 8);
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

    Outcome BlockBuilder::setDirection(bool set)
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

    Outcome BlockBuilder::string()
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
        const Gp source = guest(6);
        const Gp destination = guest(7);
        const Gp count = guest(1);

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
            loadElement(a64::w0, guestMemory(source), width);
        }
        if (writes)
        {
            storeElement(mnemonic == ZYDIS_MNEMONIC_STOSB || mnemonic == ZYDIS_MNEMONIC_STOSW || mnemonic == ZYDIS_MNEMONIC_STOSD ? guest(0) : a64::w0, guestMemory(destination), width);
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
            loadElement(a64::w1, guestMemory(destination), width);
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

    void BlockBuilder::loadElement(const Gp& out, const a64::Mem& memory, std::uint32_t width)
    {
        width == 8 ? m_Assembler.ldrb(out, memory) : width == 16 ? m_Assembler.ldrh(out, memory)
                                                                 : m_Assembler.ldr(out, memory);
    }

    void BlockBuilder::storeElement(const Gp& value, const a64::Mem& memory, std::uint32_t width)
    {
        width == 8 ? m_Assembler.strb(value, memory) : width == 16 ? m_Assembler.strh(value, memory)
                                                                   : m_Assembler.str(value, memory);
    }

    a64::Mem BlockBuilder::stackSlot()
    {
        return guestMemory(guest(StackIndex));
    }

    void BlockBuilder::pushValue(const Gp& value)
    {
        m_Assembler.sub(guest(StackIndex), guest(StackIndex), 4);
        m_Assembler.str(value, stackSlot());
    }

    Outcome BlockBuilder::push()
    {
        if (m_Instruction->operand_width != 32)
        {
            return unsupported();
        }
        const ZydisDecodedOperand& operand = m_Operands[0];
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value != ZYDIS_REGISTER_ESP)
        {
            pushValue(guestGPR32(operand.reg.value));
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

    Outcome BlockBuilder::pop()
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
                m_Assembler.ldr(guest(StackIndex), stackSlot());
            }
            else
            {
                m_Assembler.ldr(guestGPR32(operand.reg.value), stackSlot());
                m_Assembler.add(guest(StackIndex), guest(StackIndex), 4);
            }
            return Outcome::Continue;
        }
        // A memory destination is addressed with the incremented ESP.
        m_Assembler.ldr(a64::w0, stackSlot());
        m_Assembler.add(guest(StackIndex), guest(StackIndex), 4);
        address(operand);
        write(operand, a64::w0, 32);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::pushFlags()
    {
        canonicalize();
        m_Assembler.ldr(a64::w0, contextField(offsetof(ThreadContext, EFLAGS)));
        composeFlags(m_Assembler, a64::w0, a64::w0, a64::w1, a64::w2);
        pushValue(a64::w0);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::popFlags()
    {
        m_Assembler.ldr(a64::w0, stackSlot());
        m_Assembler.add(guest(StackIndex), guest(StackIndex), 4);
        // Bit 1 is always set.
        m_Assembler.orr(a64::w0, a64::w0, 2);
        m_Assembler.str(a64::w0, contextField(offsetof(ThreadContext, EFLAGS)));
        decomposeFlags(m_Assembler, a64::w0, a64::w1, a64::w2);
        m_CarryInverted = false;
        return Outcome::Continue;
    }

    Outcome BlockBuilder::pushAll()
    {
        m_Assembler.mov(a64::w0, guest(StackIndex));
        m_Assembler.sub(guest(StackIndex), guest(StackIndex), 32);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            m_Assembler.add(a64::w17, guest(StackIndex), 28 - i * 4);
            m_Assembler.str(i == StackIndex ? a64::w0 : guest(i), guestMemory(a64::w17));
        }
        return Outcome::Continue;
    }

    Outcome BlockBuilder::popAll()
    {
        for (std::uint32_t i = 0; i < 8; i++)
        {
            if (i != StackIndex)
            {
                m_Assembler.add(a64::w17, guest(StackIndex), 28 - i * 4);
                m_Assembler.ldr(guest(i), guestMemory(a64::w17));
            }
        }
        m_Assembler.add(guest(StackIndex), guest(StackIndex), 32);
        return Outcome::Continue;
    }

    std::optional<Address> BlockBuilder::branchTarget() const
    {
        ZyanU64 target = 0;
        if (m_Operands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(m_Instruction, &m_Operands[0], m_Address, &target)))
        {
            return std::nullopt;
        }
        return static_cast<Address>(target);
    }

    Outcome BlockBuilder::conditionalBranch()
    {
        const std::optional<Address> target = branchTarget();
        if (!target)
        {
            return unsupported();
        }
        Label taken = m_Assembler.new_label();
        const Gp count = guest(1);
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

    Outcome BlockBuilder::jump()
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

    void BlockBuilder::loadTarget()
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

    Outcome BlockBuilder::call()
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

    void BlockBuilder::returnCheck()
    {
        const SpanScope scope(*this, CodePart::ReturnCheck);
        Label literal = m_Assembler.new_label();
        m_Literals.push_back({ literal, m_Next, true });
        m_Assembler.ldr(a64::w16, a64::ptr(literal));
        m_Assembler.sub(a64::w16, Target, a64::w16);
        m_Assembler.cbnz(a64::w16, cold(ColdKind::ReturnMiss));
    }

    Outcome BlockBuilder::ret()
    {
        const std::uint32_t release = m_Instruction->operand_count_visible > 0 ? static_cast<std::uint32_t>(m_Operands[0].imm.value.u & 0xFFFF) : 0;
        m_Assembler.ldr(Target, stackSlot());
        addImmediate(guest(StackIndex), guest(StackIndex), 4 + release);
        canonicalize();
        m_Assembler.ldr(a64::x30, a64::ptr_post(a64::sp, 16));
        m_Assembler.ret(a64::x30);
        return Outcome::EndBlock;
    }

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

}
