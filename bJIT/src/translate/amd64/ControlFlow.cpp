#include "translate/amd64/BlockBuilder.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"

// Control flow: jumps and branches leave by linkable exits, calls are host calls whose
// returns are checked where they land, and returns are host returns. See BlockLinker.
namespace bjit::amd64translation
{
    void BlockBuilder::returnFrom(std::uint16_t release)
    {
        m_Assembler.mov(x86::r14d, stackSlot(0));
        moveStack(4 + release);
        m_Assembler.ret();
    }

    void BlockBuilder::exitTo(Address address)
    {
        m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), address);
        m_Assembler.jmp(imm(m_ExitStub));
    }

    void BlockBuilder::linkableExit(Address address)
    {
        alignLinkable();
        Label jump = m_Assembler.new_label();
        m_Assembler.bind(jump);
        // JMP rel32 to the code right after it, until linked.
        m_Assembler.embed_uint8(0xE9);
        m_Assembler.embed_uint32(0);
        m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), address);
        m_Assembler.lea(x86::r14, x86::ptr(jump));
        m_Assembler.mov(x86::qword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, ExitLink))), x86::r14);
        m_Assembler.jmp(imm(m_ExitStub));
    }

    void BlockBuilder::indirectExit()
    {
        const SpanScope scope(*this, CodePart::IndirectLookup);
        m_Assembler.mov(x86::r11, x86::qword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectTable))));
        m_Assembler.movzx(x86::r13d, x86::r14w);
        static_assert(BlockLinker::IndirectIndexBits == 16);
        m_Assembler.jmp(x86::qword_ptr(x86::r11, x86::r13, 3));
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
        switch (m_Instruction->mnemonic)
        {
        case ZYDIS_MNEMONIC_JECXZ:
            m_Assembler.jecxz(x86::ecx, taken);
            break;
        case ZYDIS_MNEMONIC_LOOP:
        case ZYDIS_MNEMONIC_LOOPE:
        case ZYDIS_MNEMONIC_LOOPNE: {
            if (m_Instruction->address_width != 32)
            {
                return unsupported();
            }
            // LOOP leaves the flags alone, so the count goes through LEA and JECXZ.
            Label done = m_Assembler.new_label();
            m_Assembler.lea(x86::ecx, x86::ptr(x86::ecx, -1));
            m_Assembler.jecxz(x86::ecx, done);
            if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_LOOPE)
            {
                m_Assembler.jz(taken);
            }
            else if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_LOOPNE)
            {
                m_Assembler.jnz(taken);
            }
            else
            {
                m_Assembler.jmp(taken);
            }
            m_Assembler.bind(done);
            break;
        }
        default:
            if (m_Instruction->mnemonic == ZYDIS_MNEMONIC_JCXZ)
            {
                return unsupported();
            }
            // Jcc encodes its condition in the low opcode bits, as AsmJit numbers them.
            m_Assembler.j(static_cast<x86::CondCode>(m_Instruction->opcode & 0x0F), taken);
            break;
        }
        linkableExit(m_Next);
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
        if (!loadFirstOperand(ScratchRegister))
        {
            return unsupported();
        }
        indirectExit();
        return Outcome::EndBlock;
    }

    Outcome BlockBuilder::call()
    {
        const std::optional<Address> target = branchTarget();
        // An indirect target is evaluated before the return address is pushed.
        if (!target && !loadFirstOperand(ScratchRegister))
        {
            return unsupported();
        }
        moveStack(-4);
        m_Assembler.mov(stackSlot(0), m_Next);
        callPushed(target, m_Next, m_FlagsLiveAfter);
        return Outcome::Continue;
    }

    void BlockBuilder::callPushed(std::optional<Address> target, Address next, bool flagsLiveAfter)
    {
        m_Next = next;
        m_FlagsLiveAfter = flagsLiveAfter;
        // A call to the next instruction, which pops its own address rather than
        // returning, only pushes it.
        if (target == m_Next)
        {
            return;
        }
        if (target)
        {
            alignLinkable();
            Label site = m_Assembler.new_label();
            m_Assembler.bind(site);
            // CALL rel32, to the unlinked path until linked.
            m_Assembler.call(cold(ColdKind::UnlinkedCall, *target, site));
        }
        else
        {
            const SpanScope scope(*this, CodePart::IndirectLookup);
            m_Assembler.mov(x86::r11, x86::qword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectTable))));
            m_Assembler.movzx(x86::r13d, x86::r14w);
            static_assert(BlockLinker::IndirectIndexBits == 16);
            m_Assembler.call(x86::qword_ptr(x86::r11, x86::r13, 3));
        }
        returnCheck();
    }

    void BlockBuilder::returnCheck()
    {
        const SpanScope scope(*this, CodePart::ReturnCheck);
        // The checked value's offset in its instruction, after REX, opcode and ModRM.
        constexpr std::size_t ValueOffset = 3;
        const auto pad = [&]
        {
            while ((m_Assembler.offset() + ValueOffset) % 4 != 0)
            {
                m_Assembler.embed_uint8(0x90);
            }
        };
        const auto record = [&](std::uint32_t retired)
        {
            m_ReturnChecks.push_back({ static_cast<std::uint32_t>(m_Assembler.offset() + ValueOffset - IndirectEntrySize), retired });
        };
        // No guest code lies at the address a retired check accepts.
        constexpr std::uint32_t Nowhere = 0xFFFFFFFF;
        if (m_FlagsLiveAfter)
        {
            m_Assembler.mov(x86::r13, x86::rcx);
            pad();
            record(0u - Nowhere);
            // LEA ECX, [R14 + disp32]: ECX is zero where R14D is m_Next.
            static constexpr std::uint8_t Lea[] = { 0x41, 0x8D, 0x8E };
            m_Assembler.embed(Lea, sizeof(Lea));
            m_Assembler.embed_uint32(0u - m_Next);
            Label hit = m_Assembler.new_label();
            m_Assembler.short_().jecxz(x86::ecx, hit);
            m_Assembler.jmp(cold(ColdKind::ReturnMissKeepingFlags));
            m_Assembler.bind(hit);
            m_Assembler.mov(x86::rcx, x86::r13);
            return;
        }
        pad();
        record(Nowhere);
        // CMP R14D, imm32.
        static constexpr std::uint8_t Cmp[] = { 0x41, 0x81, 0xFE };
        m_Assembler.embed(Cmp, sizeof(Cmp));
        m_Assembler.embed_uint32(m_Next);
        m_Assembler.jne(cold(ColdKind::ReturnMiss));
    }

    Outcome BlockBuilder::ret()
    {
        returnFrom(m_Instruction->operand_count_visible > 0 ? static_cast<std::uint16_t>(m_Operands[0].imm.value.u) : std::uint16_t{ 0 });
        return Outcome::EndBlock;
    }
}
