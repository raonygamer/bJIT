#include "translate/amd64/BlockBuilder.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/amd64/Encoding.hpp"
#include "translate/amd64/WriteMarks.hpp"

#include <algorithm>
#include <array>
#include <bit>

// The guest's instructions as they are, re-encoded for 64-bit mode: memory operands made to
// reach the guest's memory, FS made the thread's KPCR, ESP renamed to R9, and with based
// addressing the base added.
namespace bjit::amd64translation
{
    std::optional<x86::Mem> BlockBuilder::memoryOf(const ZydisDecodedOperand& operand)
    {
        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
        {
            return std::nullopt;
        }
        const ZydisRegister segment = operand.mem.segment;
        if (segment != ZYDIS_REGISTER_DS && segment != ZYDIS_REGISTER_SS && segment != ZYDIS_REGISTER_ES && segment != ZYDIS_REGISTER_NONE)
        {
            return std::nullopt;
        }
        const ZydisRegister base = operand.mem.base;
        const ZydisRegister index = operand.mem.index;
        if ((base != ZYDIS_REGISTER_NONE && !isGPR32(base)) || (index != ZYDIS_REGISTER_NONE && !isGPR32(index)))
        {
            return std::nullopt;
        }
        const auto displacement = static_cast<std::int32_t>(operand.mem.disp.value);
        const auto shift = static_cast<std::uint32_t>(std::countr_zero(static_cast<std::uint32_t>(std::max<std::uint8_t>(operand.mem.scale, 1))));
        x86::Mem memory;
        if (m_Based)
        {
            const bool shortDisplacement = displacement > -ShortDisplacement && displacement < ShortDisplacement;
            if (index == ZYDIS_REGISTER_NONE && base == ZYDIS_REGISTER_ESP)
            {
                memory = x86::ptr(x86::r9, displacement);
            }
            else if (index == ZYDIS_REGISTER_NONE && base != ZYDIS_REGISTER_NONE && shortDisplacement)
            {
                memory = x86::ptr(x86::r12, hostGPR32(base).r64(), 0, displacement);
            }
            else if (index == ZYDIS_REGISTER_NONE && base == ZYDIS_REGISTER_NONE && displacement >= 0)
            {
                memory = x86::ptr(x86::r12, displacement);
            }
            else if (!addressInto(operand))
            {
                return std::nullopt;
            }
            else
            {
                memory = x86::ptr(x86::r12, x86::r13);
            }
        }
        else if (base != ZYDIS_REGISTER_NONE && index != ZYDIS_REGISTER_NONE)
        {
            memory = x86::ptr(hostGPR32(base), hostGPR32(index), shift, displacement);
        }
        else if (base != ZYDIS_REGISTER_NONE)
        {
            memory = x86::ptr(hostGPR32(base), displacement);
        }
        else if (!addressInto(operand))
        {
            return std::nullopt;
        }
        else
        {
            memory = x86::ptr(x86::r13);
        }
        memory.set_size(operand.size / 8);
        return memory;
    }

    bool BlockBuilder::emit(ZydisEncoderRequest& encoderRequest)
    {
        std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes;
        ZyanUSize length = bytes.size();
        renameStackPointer(encoderRequest);
        // 32-bit addressing, but for operands rebase made 64-bit.
        for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
        {
            const ZydisEncoderOperand& operand = encoderRequest.operands[i];
            if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
            {
                const bool wide = isGPR64(operand.mem.base) || isGPR64(operand.mem.index);
                encoderRequest.address_size_hint = wide ? ZYDIS_ADDRESS_SIZE_HINT_64 : ZYDIS_ADDRESS_SIZE_HINT_32;
            }
        }
        if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&encoderRequest, bytes.data(), &length)))
        {
            return false;
        }
        m_Assembler.embed(bytes.data(), length);
        return true;
    }

    bool BlockBuilder::originalRequest(ZydisEncoderRequest& out)
    {
        if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(m_Instruction, m_Operands, m_Instruction->operand_count_visible, &out)))
        {
            return false;
        }
        out.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
        out.prefixes &= ~SegmentPrefixes;

        for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
        {
            const ZydisDecodedOperand& operand = m_Operands[i];
            if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
            {
                continue;
            }
            if (operand.mem.segment == ZYDIS_REGISTER_GS || (operand.mem.segment == ZYDIS_REGISTER_FS && operand.visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT))
            {
                return false;
            }
            if (operand.mem.segment == ZYDIS_REGISTER_FS && !relocateFS(out.operands[i]))
            {
                return false;
            }
        }
        return true;
    }

    bool BlockBuilder::relocateFS(ZydisEncoderOperand& memory)
    {
        ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(AddressRegister), memory });
        lea.operands[1].mem.size = 4;
        if (!emit(lea))
        {
            return false;
        }
        // LEA keeps the guest's flags intact.
        m_Assembler.mov(x86::r14d, contextField(offsetof(ThreadContext, KPCR)));
        m_Assembler.lea(x86::r13d, x86::ptr(x86::r13d, x86::r14d));
        memory.mem.base = AddressRegister;
        memory.mem.index = ZYDIS_REGISTER_NONE;
        memory.mem.scale = 0;
        memory.mem.displacement = 0;
        return true;
    }

    bool BlockBuilder::rebase(ZydisEncoderOperand& operand, const ZydisDecodedOperand& decoded)
    {
        if (!m_Based || operand.type != ZYDIS_OPERAND_TYPE_MEMORY || decoded.mem.type != ZYDIS_MEMOP_TYPE_MEM)
        {
            return true;
        }
        auto& memory = operand.mem;
        const bool shortDisplacement = memory.displacement > -ShortDisplacement && memory.displacement < ShortDisplacement;
        if (memory.index == ZYDIS_REGISTER_NONE)
        {
            // R9 already is ESP plus the base, and stack addresses never wrap.
            if (memory.base == ZYDIS_REGISTER_ESP)
            {
                memory.base = ZYDIS_REGISTER_R9;
                return true;
            }
            // The guest's registers are zero-extended.
            if (memory.base != ZYDIS_REGISTER_NONE && shortDisplacement)
            {
                memory.index = widened(memory.base);
                memory.scale = 1;
                memory.base = BaseRegister;
                return true;
            }
            if (memory.base == ZYDIS_REGISTER_NONE && memory.displacement >= 0 && memory.displacement <= INT32_MAX)
            {
                memory.base = BaseRegister;
                return true;
            }
        }
        ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(AddressRegister), operand });
        lea.operands[1].mem.size = 4;
        if (!emit(lea))
        {
            return false;
        }
        memory.base = BaseRegister;
        memory.index = widened(AddressRegister);
        memory.scale = 1;
        memory.displacement = 0;
        return true;
    }

    bool BlockBuilder::rebaseAll(ZydisEncoderRequest& out)
    {
        for (std::uint8_t i = 0; i < out.operand_count; i++)
        {
            if (!rebase(out.operands[i], m_Operands[i]))
            {
                return false;
            }
        }
        return true;
    }

    bool BlockBuilder::loadFirstOperand(ZydisRegister destination)
    {
        const ZydisDecodedOperand& operand = m_Operands[0];
        if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            ZydisEncoderRequest mov = request(ZYDIS_MNEMONIC_MOV, { registerOperand(destination), immediateOperand(static_cast<std::int32_t>(operand.imm.value.s)) });
            return emit(mov);
        }
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
        {
            if (!isGPR32(operand.reg.value))
            {
                return false;
            }
            ZydisEncoderRequest mov = request(ZYDIS_MNEMONIC_MOV, { registerOperand(destination), registerOperand(operand.reg.value) });
            return emit(mov);
        }
        ZydisEncoderRequest original;
        if (!originalRequest(original))
        {
            return false;
        }
        ZydisEncoderRequest mov = request(ZYDIS_MNEMONIC_MOV, { registerOperand(destination), original.operands[0] });
        return rebase(mov.operands[1], operand) && emit(mov);
    }

    ZydisEncoderOperand BlockBuilder::encoderMemory(const ZydisDecodedOperand& operand, std::int64_t displacement)
    {
        ZydisEncoderOperand memory{};
        memory.type = ZYDIS_OPERAND_TYPE_MEMORY;
        memory.mem.base = operand.mem.base;
        memory.mem.index = operand.mem.index;
        memory.mem.scale = operand.mem.index == ZYDIS_REGISTER_NONE ? 0 : operand.mem.scale;
        memory.mem.displacement = displacement;
        memory.mem.size = 4;
        return memory;
    }

    bool BlockBuilder::addressInto(const ZydisDecodedOperand& operand)
    {
        ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(AddressRegister), encoderMemory(operand, operand.mem.disp.value) });
        return emit(lea);
    }

    Outcome BlockBuilder::rewritten()
    {
        if (m_Rewrite && m_Rewrite->Kind == StackForwarding::Rewrite::Rebuild && m_Rewriter.rebuild(*m_Rewrite, m_Operands[0].reg.value, static_cast<std::int32_t>(m_Operands[1].mem.disp.value)))
        {
            return Outcome::Continue;
        }
        const Outcome outcome = reencode();
        if (outcome == Outcome::Continue && m_Rewrite && m_Rewrite->Kind == StackForwarding::Rewrite::Stash)
        {
            m_Rewriter.stash(*m_Rewrite, m_Index, m_Operands[1]);
        }
        return outcome;
    }

    Outcome BlockBuilder::reencode()
    {
        ZydisEncoderRequest encoderRequest;
        if (!originalRequest(encoderRequest))
        {
            return unsupported();
        }
        const Writes written = writes();
        const bool own = m_Marks.Mark == MarkPlan::Kind::Own || written.Operand < 0;
        if (own && !span(CodePart::WriteMarks, [&]
        {
            return prepareMarks(written, encoderRequest);
        }))
        {
            return unsupported();
        }
        Outcome outcome = Outcome::Continue;
        if (m_Based)
        {
            outcome = reencodeBased(encoderRequest);
        }
        else
        {
            std::optional<x86::Gp> borrowed;
            if (!borrowAddress(encoderRequest, borrowed) || !emit(encoderRequest))
            {
                outcome = unsupported();
            }
            else if (borrowed)
            {
                m_Assembler.mov(*borrowed, x86::r14);
            }
        }
        if (outcome == Outcome::Continue && own)
        {
            const SpanScope scope(*this, CodePart::WriteMarks);
            finishMarks(written);
        }
        else if (outcome == Outcome::Continue && m_Marks.Mark == MarkPlan::Kind::Span && !span(CodePart::WriteMarks, [&]
        {
            return markSpan(written);
        }))
        {
            return unsupported();
        }
        return outcome;
    }

    Outcome BlockBuilder::reencodeBased(ZydisEncoderRequest& encoderRequest)
    {
        bool stackWritten = false;
        std::array<ZydisRegister, 2> implicitBases{};
        std::size_t implicitCount = 0;
        for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
        {
            const ZydisDecodedOperand& operand = m_Operands[i];
            const bool visible = i < m_Instruction->operand_count_visible;
            if (writesStackPointer(operand))
            {
                if (!visible || operand.reg.value != ZYDIS_REGISTER_ESP)
                {
                    return unsupported();
                }
                stackWritten = true;
            }
            if (visible || operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
            {
                continue;
            }
            const ZydisRegister base = operand.mem.base;
            if (!isGPR32(base) || base == ZYDIS_REGISTER_ESP)
            {
                return unsupported();
            }
            if (std::find(implicitBases.begin(), implicitBases.begin() + implicitCount, base) == implicitBases.begin() + implicitCount)
            {
                if (implicitCount == implicitBases.size())
                {
                    return unsupported();
                }
                implicitBases[implicitCount++] = base;
            }
        }
        if (stackWritten)
        {
            if (implicitCount != 0)
            {
                return unsupported();
            }
            m_Assembler.mov(x86::r14d, x86::r9d);
            for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
            {
                ZydisEncoderOperand& operand = encoderRequest.operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value == ZYDIS_REGISTER_ESP)
                {
                    operand.reg.value = ScratchRegister;
                }
            }
        }
        if (!rebaseAll(encoderRequest))
        {
            return unsupported();
        }
        if (borrowedAddress(encoderRequest) && (stackWritten || implicitCount != 0))
        {
            return unsupported();
        }
        std::optional<x86::Gp> borrowed;
        if (!borrowAddress(encoderRequest, borrowed))
        {
            return unsupported();
        }
        for (std::size_t i = 0; i < implicitCount; i++)
        {
            const x86::Gp reg = hostGPR32(implicitBases[i]).r64();
            m_Assembler.lea(reg, x86::ptr(reg, x86::r12));
        }
        if (implicitCount != 0)
        {
            encoderRequest.address_size_hint = ZYDIS_ADDRESS_SIZE_HINT_64;
        }
        if (!emit(encoderRequest))
        {
            return unsupported();
        }
        // The base's low half is zero, so the low half is the guest's address.
        for (std::size_t i = 0; i < implicitCount; i++)
        {
            const x86::Gp reg = hostGPR32(implicitBases[i]);
            m_Assembler.mov(reg, reg);
        }
        if (borrowed)
        {
            m_Assembler.mov(*borrowed, x86::r14);
        }
        if (stackWritten)
        {
            setStack(x86::r14d);
        }
        return Outcome::Continue;
    }

    ZydisEncoderOperand* BlockBuilder::borrowedAddress(ZydisEncoderRequest& encoderRequest) const
    {
        if (!usesHighByte())
        {
            return nullptr;
        }
        for (std::uint8_t i = 0; i < encoderRequest.operand_count; i++)
        {
            ZydisEncoderOperand& operand = encoderRequest.operands[i];
            if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY && (isExtended(operand.mem.base) || isExtended(operand.mem.index) || operand.mem.base == ZYDIS_REGISTER_ESP))
            {
                return &operand;
            }
        }
        return nullptr;
    }

    bool BlockBuilder::borrowAddress(ZydisEncoderRequest& encoderRequest, std::optional<x86::Gp>& borrowed)
    {
        ZydisEncoderOperand* const operand = borrowedAddress(encoderRequest);
        if (!operand)
        {
            return true;
        }
        const std::optional<ZydisRegister> free = unusedRegister();
        if (!free)
        {
            return false;
        }
        borrowed = hostGPR32(*free).r64();
        m_Assembler.mov(x86::r14, *borrowed);
        // The guest's 32-bit address, zero-extended, or with the base, the host's.
        ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(m_Based ? widened(*free) : *free), *operand });
        lea.operands[1].mem.size = m_Based ? 8 : 4;
        if (!emit(lea))
        {
            return false;
        }
        operand->mem.base = widened(*free);
        operand->mem.index = ZYDIS_REGISTER_NONE;
        operand->mem.scale = 0;
        operand->mem.displacement = 0;
        return true;
    }

    bool BlockBuilder::usesHighByte() const
    {
        for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
        {
            if (m_Operands[i].type == ZYDIS_OPERAND_TYPE_REGISTER && isHighByte(m_Operands[i].reg.value))
            {
                return true;
            }
        }
        return false;
    }

    std::optional<ZydisRegister> BlockBuilder::unusedRegister() const
    {
        for (const ZydisRegister candidate : { ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI, ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EBX, ZYDIS_REGISTER_EAX })
        {
            bool used = false;
            for (std::uint8_t i = 0; i < m_Instruction->operand_count && !used; i++)
            {
                const ZydisDecodedOperand& operand = m_Operands[i];
                if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    used = widened(operand.reg.value) == widened(candidate);
                }
                else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    used = widened(operand.mem.base) == widened(candidate) || widened(operand.mem.index) == widened(candidate);
                }
            }
            if (!used)
            {
                return candidate;
            }
        }
        return std::nullopt;
    }
}
