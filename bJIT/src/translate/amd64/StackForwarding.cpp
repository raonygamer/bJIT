#include "translate/amd64/BlockBuilder.hpp"

// Magnum's store forwarding on the guest's stack: see magnum/StackForwarding.hpp.
namespace bjit::amd64translation
{
    namespace
    {
        x86::Vec stashRegister(std::int32_t stash)
        {
            return x86::xmm(static_cast<std::uint32_t>(StackForwarding::FirstStash + stash));
        }
    }

    void BlockBuilder::stashStore()
    {
        const x86::Vec stash = stashRegister(m_Rewrite->Stash);
        const ZydisDecodedOperand& source = m_Operands[1];
        if (source.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            m_Assembler.mov(x86::r14d, static_cast<std::uint32_t>(source.imm.value.u));
            m_Assembler.movd(stash, x86::r14d);
        }
        else if (isGPR32(source.reg.value))
        {
            m_Assembler.movd(stash, hostGPR32(source.reg.value));
        }
        else
        {
            m_Assembler.movaps(stash, guestXMM(source.reg.value));
        }
        m_StashedBy[m_Rewrite->Stash] = m_Index;
        m_Stashed[m_Rewrite->Stash] = true;
        m_StashedStores++;
    }

    bool BlockBuilder::rebuildLoad()
    {
        for (std::uint8_t lane = 0; lane < StackForwarding::LaneCount; lane++)
        {
            const std::int8_t stash = m_Rewrite->Lanes[lane];
            if (stash != StackForwarding::FromMemory && (!m_Stashed[stash] || m_StashedBy[stash] != m_Rewrite->StashedBy[lane]))
            {
                return false;
            }
        }
        const x86::Vec destination = guestXMM(m_Operands[0].reg.value);
        const auto displacement = static_cast<std::int32_t>(m_Operands[1].mem.disp.value);
        // Lane's value: its stash register, or temporary loaded from memory.
        const auto lane = [&](std::uint8_t index, x86::Vec temporary)
        {
            const std::int8_t stash = m_Rewrite->Lanes[index];
            if (stash != StackForwarding::FromMemory)
            {
                return stashRegister(stash);
            }
            m_Assembler.movss(temporary, stackSlot(displacement + index * 4));
            return temporary;
        };
        const auto first = [&](std::uint8_t index, x86::Vec target)
        {
            const std::int8_t stash = m_Rewrite->Lanes[index];
            if (stash != StackForwarding::FromMemory)
            {
                m_Assembler.movaps(target, stashRegister(stash));
            }
            else
            {
                m_Assembler.movss(target, stackSlot(displacement + index * 4));
            }
        };
        first(0, destination);
        m_Assembler.unpcklps(destination, lane(1, x86::xmm9));
        first(2, x86::xmm10);
        m_Assembler.unpcklps(x86::xmm10, lane(3, x86::xmm11));
        m_Assembler.movlhps(destination, x86::xmm10);
        m_RebuiltLoads++;
        return true;
    }
}
