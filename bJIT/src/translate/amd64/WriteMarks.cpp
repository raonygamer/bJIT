#include "translate/amd64/BlockBuilder.hpp"

#include "memory/WriteWatch.hpp"
#include "translate/amd64/Encoding.hpp"
#include "translate/amd64/WriteMarks.hpp"

// Write marks: the pages each store writes, marked in GuestWrites' map after it, as
// amd64/WriteMarks.hpp describes.
namespace bjit::amd64translation
{
    bool BlockBuilder::markWritten(const ZydisDecodedOperand& operand)
    {
        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
        {
            return false;
        }
        if (operand.mem.base == ZYDIS_REGISTER_ESP)
        {
            return true;
        }
        const auto size = static_cast<std::int32_t>(operand.size / 8);
        return span(CodePart::WriteMarks, [&]
        {
            if (!preparePage(encoderMemory(operand, operand.mem.disp.value), size))
            {
                return false;
            }
            markPages(size);
            return true;
        });
    }

    BlockBuilder::Writes BlockBuilder::writes() const
    {
        Writes found;
        for (std::uint8_t i = 0; i < m_Instruction->operand_count; i++)
        {
            const ZydisDecodedOperand& operand = m_Operands[i];
            if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM || (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0 || operand.mem.base == ZYDIS_REGISTER_ESP)
            {
                continue;
            }
            found.Repeated = (m_Instruction->attributes & ZYDIS_ATTRIB_HAS_REP) != 0 && isGPR32(operand.mem.base);
            found.Size = operand.size / 8;
            if (i < m_Instruction->operand_count_visible && !found.Repeated)
            {
                found.Operand = i;
            }
            else
            {
                found.Implicit = operand.mem.base;
            }
        }
        return found;
    }

    bool BlockBuilder::prepareMarks(const Writes& written, const ZydisEncoderRequest& encoderRequest)
    {
        if (written.Operand >= 0)
        {
            return preparePage(encoderRequest.operands[written.Operand], written.Size);
        }
        if (written.Implicit != ZYDIS_REGISTER_NONE)
        {
            if (!isGPR32(written.Implicit))
            {
                return false;
            }
            m_Assembler.mov(marks::Page, hostGPR32(written.Implicit));
            if (!written.Repeated)
            {
                toPages(written.Size);
            }
        }
        return true;
    }

    void BlockBuilder::finishMarks(const Writes& written)
    {
        if (written.Repeated)
        {
            markRange(hostGPR32(written.Implicit), written.Size);
        }
        else if (written.any())
        {
            markPages(written.Size);
        }
    }

    bool BlockBuilder::markSpan(const Writes& written)
    {
        const ZydisDecodedOperand& store = m_Operands[written.Operand];
        ZydisEncoderOperand memory{};
        memory.type = ZYDIS_OPERAND_TYPE_MEMORY;
        memory.mem.base = store.mem.base;
        memory.mem.index = store.mem.index;
        memory.mem.scale = store.mem.index == ZYDIS_REGISTER_NONE ? 0 : store.mem.scale;
        memory.mem.displacement = m_Marks.First;
        if (!preparePage(memory, m_Marks.Size))
        {
            return false;
        }
        markPages(m_Marks.Size);
        return true;
    }

    bool BlockBuilder::preparePage(const ZydisEncoderOperand& memory, std::int32_t size)
    {
        ZydisEncoderRequest lea = request(ZYDIS_MNEMONIC_LEA, { registerOperand(ZYDIS_REGISTER_R11D), memory });
        lea.operands[1].mem.size = 4;
        if (!emit(lea))
        {
            return false;
        }
        toPages(size);
        return true;
    }

    void BlockBuilder::toPages(std::int32_t size)
    {
        const bool last = size > 1;
        if (last)
        {
            m_Assembler.lea(marks::Last, x86::ptr(marks::Page, size - 1));
        }
        if (m_Features.BMI2)
        {
            m_Assembler.shrx(marks::Page, marks::Page, marks::Count);
            if (last)
            {
                m_Assembler.shrx(marks::Last, marks::Last, marks::Count);
            }
            return;
        }
        m_Assembler.pushfq();
        m_Assembler.shr(marks::Page, GuestWrites::PageShift);
        if (last)
        {
            m_Assembler.shr(marks::Last, GuestWrites::PageShift);
        }
        m_Assembler.popfq();
    }

    void BlockBuilder::markPages(std::int32_t size)
    {
        m_Assembler.mov(x86::byte_ptr(marks::Map, marks::Page.r64()), GuestWrites::Written);
        if (size > 1)
        {
            m_Assembler.mov(x86::byte_ptr(marks::Map, marks::Last.r64()), GuestWrites::Written);
        }
    }

    void BlockBuilder::markRange(x86::Gp end, std::int32_t size)
    {
        Label backwards = m_Assembler.new_label();
        Label ordered = m_Assembler.new_label();
        Label next = m_Assembler.new_label();
        m_Assembler.pushfq();
        m_Assembler.mov(x86::r13d, end);
        m_Assembler.cmp(marks::Page, x86::r13d);
        m_Assembler.ja(backwards);
        m_Assembler.lea(x86::r13d, x86::ptr(x86::r13d, -1));
        m_Assembler.jmp(ordered);
        m_Assembler.bind(backwards);
        m_Assembler.lea(x86::r14d, x86::ptr(x86::r13d, size));
        m_Assembler.lea(x86::r13d, x86::ptr(marks::Page, size - 1));
        m_Assembler.mov(marks::Page, x86::r14d);
        m_Assembler.bind(ordered);
        m_Assembler.shr(marks::Page, GuestWrites::PageShift);
        m_Assembler.shr(x86::r13d, GuestWrites::PageShift);
        m_Assembler.bind(next);
        m_Assembler.mov(x86::byte_ptr(marks::Map, marks::Page.r64()), GuestWrites::Written);
        m_Assembler.inc(marks::Page);
        m_Assembler.cmp(marks::Page, x86::r13d);
        m_Assembler.jbe(next);
        m_Assembler.popfq();
    }
}
