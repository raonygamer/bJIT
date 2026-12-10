#include "translate/amd64/BlockBuilder.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/DecodedInstruction.hpp"
#include "translate/amd64/RuleEmitter.hpp"

#include <bjit/Execution.hpp>

#include <algorithm>

namespace bjit::amd64translation
{
    Outcome BlockBuilder::translate(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands, Address address, std::uint32_t index, const StackForwarding::Action* rewrite, const MarkPlan& marks, bool flagsLiveAfter)
    {
        m_Instruction = &instruction;
        m_Operands = operands;
        m_Address = address;
        m_Next = address + instruction.length;
        m_Index = index;
        m_Rewrite = rewrite;
        m_Marks = marks;
        m_FlagsLiveAfter = flagsLiveAfter;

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
        if ((instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR)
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
        case ZYDIS_CATEGORY_INTERRUPT:
        case ZYDIS_CATEGORY_SYSCALL:
        case ZYDIS_CATEGORY_SYSTEM:
            return unsupported();
        default:
            break;
        }
        switch (instruction.mnemonic)
        {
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
            return leave();
        case ZYDIS_MNEMONIC_ENTER:
        case ZYDIS_MNEMONIC_PUSHF:
        case ZYDIS_MNEMONIC_POPF:
        case ZYDIS_MNEMONIC_PUSHA:
        case ZYDIS_MNEMONIC_POPA:
            return unsupported();
        default:
            return rewritten();
        }
    }

    x86::Mem BlockBuilder::constant(std::span<const std::byte> bytes, std::uint32_t alignment)
    {
        const Label label = m_Assembler.new_label();
        m_Constants.push_back({ label, { bytes.begin(), bytes.end() }, std::max<std::uint32_t>(alignment, 1) });
        return x86::ptr(label);
    }

    void BlockBuilder::stop(StopReason reason, Address address)
    {
        m_Assembler.mov(contextField(offsetof(ThreadContext, Stop)), static_cast<std::uint32_t>(reason));
        exitTo(address);
    }

    void BlockBuilder::finish()
    {
        for (const ColdPath& cold : m_Cold)
        {
            m_Assembler.bind(cold.Entry);
            switch (cold.Kind)
            {
            case ColdKind::UnlinkedCall:
                // The return frame the call pushed is dropped with the others.
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP)), cold.Target);
                m_Assembler.lea(x86::r14, x86::ptr(cold.Site));
                m_Assembler.mov(x86::qword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, ExitLink))), x86::r14);
                m_Assembler.jmp(imm(m_ExitStub));
                break;
            case ColdKind::ReturnMissKeepingFlags:
                m_Assembler.mov(x86::rcx, x86::r13);
                indirectExit();
                break;
            case ColdKind::ReturnMiss:
                indirectExit();
                break;
            }
        }
        m_Cold.clear();
        // The rules' data, after all the code.
        for (const Constant& constant : m_Constants)
        {
            m_Assembler.align(AlignMode::kData, constant.Alignment);
            m_Assembler.bind(constant.At);
            m_Assembler.embed(constant.Bytes.data(), constant.Bytes.size());
        }
        m_Constants.clear();
    }

    Label BlockBuilder::cold(ColdKind kind, Address target, Label site)
    {
        Label label = m_Assembler.new_label();
        m_Cold.push_back({ label, kind, target, site });
        return label;
    }

    void BlockBuilder::alignLinkable()
    {
        while ((m_Assembler.offset() + 1) % 4 != 0)
        {
            m_Assembler.embed_uint8(0x90);
        }
    }

    Outcome BlockBuilder::readTimeStampCounter()
    {
        m_Assembler.mov(contextField(offsetof(ThreadContext, Service)), static_cast<std::uint32_t>(ServiceRequest::ReadTimeStampCounter));
        exitTo(m_Next);
        return Outcome::EndBlock;
    }

    Outcome BlockBuilder::unsupported()
    {
        stop(StopReason::UnsupportedInstruction, m_Address);
        return Outcome::EndBlock;
    }

    std::optional<Outcome> BlockBuilder::ruled(const TranslationRule& rule, const TranslationContext& context, std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count)
    {
        const DecodedInstruction& last = block[index + count - 1];
        RuleEmitter emitter(*this, context);
        {
            const SpanScope scope(*this, CodePart::Rule);
            if (!rule.translate(emitter, count))
            {
                return std::nullopt;
            }
        }
        if (emitter.ended())
        {
            return Outcome::EndBlock;
        }
        // The last instruction ended the block, but the rule did not.
        if (endsBlock(last.Instruction))
        {
            stop(StopReason::UnsupportedInstruction, last.Address);
            return Outcome::EndBlock;
        }
        return Outcome::Continue;
    }
}
