#include "translate/amd64/RuleEmitter.hpp"

namespace bjit::amd64translation
{
    x86::Gp RuleEmitter::hostRegister(ZydisRegister reg) const
    {
        const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
        const bool stack = widened(reg) == ZYDIS_REGISTER_RSP;
        switch (kind)
        {
        case ZYDIS_REGCLASS_GPR32:
            return hostGPR32(reg);
        case ZYDIS_REGCLASS_GPR16:
            return stack ? x86::r9w : x86::gpw(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AX));
        case ZYDIS_REGCLASS_GPR8:
            if (isHighByte(reg))
            {
                return x86::gpb_hi(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AH));
            }
            if (reg >= ZYDIS_REGISTER_AL && reg <= ZYDIS_REGISTER_BL)
            {
                return x86::gpb_lo(static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_AL));
            }
            return {};
        default:
            return {};
        }
    }
}
