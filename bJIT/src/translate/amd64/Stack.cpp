#include "translate/amd64/BlockBuilder.hpp"

#include "translate/amd64/Encoding.hpp"
#include "translate/amd64/WriteMarks.hpp"

// The guest's stack, through R9: pushes and pops of four bytes, the flags and all the
// general registers, and LEAVE. ESP moves by LEA, which leaves the flags alone.
namespace bjit::amd64translation
{
    x86::Mem BlockBuilder::stackSlot(std::int32_t displacement) const
    {
        return x86::dword_ptr(stackPointer(), displacement);
    }

    void BlockBuilder::moveStack(std::int32_t delta)
    {
        m_Assembler.lea(m_Based ? x86::r9 : x86::r9d, x86::ptr(x86::r9, delta));
    }

    void BlockBuilder::setStack(x86::Gp value)
    {
        if (m_Based)
        {
            m_Assembler.lea(x86::r9, x86::ptr(x86::r12, value.r64()));
        }
        else
        {
            m_Assembler.mov(x86::r9d, value);
        }
    }

    Outcome BlockBuilder::pushValue(x86::Gp value)
    {
        moveStack(-4);
        m_Assembler.mov(stackSlot(0), value);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::push()
    {
        if (m_Instruction->operand_width != 32)
        {
            return unsupported();
        }
        // A register other than ESP, or an immediate, is stored as it is; anything else
        // is evaluated before ESP changes.
        const ZydisDecodedOperand& operand = m_Operands[0];
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && isGPR32(operand.reg.value) && operand.reg.value != ZYDIS_REGISTER_ESP)
        {
            return pushValue(hostGPR32(operand.reg.value));
        }
        if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            moveStack(-4);
            m_Assembler.mov(stackSlot(0), static_cast<std::int32_t>(operand.imm.value.s));
            return Outcome::Continue;
        }
        if (!loadFirstOperand(ScratchRegister))
        {
            return unsupported();
        }
        return pushValue(x86::r14d);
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
            if (!isGPR32(operand.reg.value))
            {
                return unsupported();
            }
            if (operand.reg.value == ZYDIS_REGISTER_ESP)
            {
                m_Assembler.mov(x86::r14d, stackSlot(0));
                setStack(x86::r14d);
            }
            else
            {
                m_Assembler.mov(hostGPR32(operand.reg.value), stackSlot(0));
                moveStack(4);
            }
            return Outcome::Continue;
        }
        // A memory destination is addressed with the incremented ESP.
        ZydisEncoderRequest original;
        if (!originalRequest(original))
        {
            return unsupported();
        }
        m_Assembler.mov(x86::r14d, stackSlot(0));
        moveStack(4);
        const bool marked = operand.mem.base != ZYDIS_REGISTER_ESP;
        if (marked && !preparePage(original.operands[0], 4))
        {
            return unsupported();
        }
        ZydisEncoderRequest store = request(ZYDIS_MNEMONIC_MOV, { original.operands[0], registerOperand(ScratchRegister) });
        if (!rebase(store.operands[0], operand) || !emit(store))
        {
            return unsupported();
        }
        if (marked)
        {
            markPages(4);
        }
        return Outcome::Continue;
    }

    Outcome BlockBuilder::pushFlags()
    {
        m_Assembler.pushfq();
        m_Assembler.pop(x86::r14);
        return pushValue(x86::r14d);
    }

    Outcome BlockBuilder::popFlags()
    {
        m_Assembler.mov(x86::r14d, stackSlot(0));
        moveStack(4);
        m_Assembler.push(x86::r14);
        m_Assembler.popfq();
        return Outcome::Continue;
    }

    Outcome BlockBuilder::pushAll()
    {
        moveStack(-32);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            const x86::Mem slot = stackSlot(std::int32_t(28 - i * 4));
            if (i == 4)
            {
                m_Assembler.lea(x86::r14d, x86::ptr(stackPointer(), 32));
                m_Assembler.mov(slot, x86::r14d);
            }
            else
            {
                m_Assembler.mov(slot, x86::gpd(i));
            }
        }
        return Outcome::Continue;
    }

    Outcome BlockBuilder::popAll()
    {
        for (std::uint32_t i = 0; i < 8; i++)
        {
            if (i != 4)
            {
                m_Assembler.mov(x86::gpd(i), stackSlot(std::int32_t(28 - i * 4)));
            }
        }
        moveStack(32);
        return Outcome::Continue;
    }

    Outcome BlockBuilder::leave()
    {
        setStack(x86::ebp);
        m_Assembler.mov(x86::ebp, stackSlot(0));
        moveStack(4);
        return Outcome::Continue;
    }
}
