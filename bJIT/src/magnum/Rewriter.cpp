#include "magnum/Rewriter.hpp"

#include "magnum/amd64/Rewriter.hpp"

namespace bjit::magnum
{
    bool Rewriter::stash(const StackForwarding::Action& action, std::uint32_t index, const ZydisDecodedOperand& source)
    {
        switch (m_Backend)
        {
        case Backend::amd64: {
            asmjit::x86::Assembler* const assembler = assemblerOf<asmjit::x86::Assembler>(m_Assembler);
            if (assembler == nullptr)
            {
                return false;
            }
            amd64::stash(*assembler, action.Stash, source);
            break;
        }
        case Backend::aarch64:
            return false;
        }
        m_StashedBy[action.Stash] = index;
        m_Stashed[action.Stash] = true;
        m_StashedStores++;
        return true;
    }

    bool Rewriter::rebuild(const StackForwarding::Action& action, ZydisRegister destination, std::int32_t displacement)
    {
        for (std::uint8_t lane = 0; lane < StackForwarding::LaneCount; lane++)
        {
            const std::int8_t stash = action.Lanes[lane];
            if (stash != StackForwarding::FromMemory && (!m_Stashed[stash] || m_StashedBy[stash] != action.StashedBy[lane]))
            {
                return false;
            }
        }
        switch (m_Backend)
        {
        case Backend::amd64: {
            asmjit::x86::Assembler* const assembler = assemblerOf<asmjit::x86::Assembler>(m_Assembler);
            if (assembler == nullptr)
            {
                return false;
            }
            amd64::rebuild(*assembler, action, destination, displacement);
            break;
        }
        case Backend::aarch64:
            return false;
        }
        m_RebuiltLoads++;
        return true;
    }
}
