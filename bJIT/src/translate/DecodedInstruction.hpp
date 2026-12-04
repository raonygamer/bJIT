#pragma once

#include <bjit/Memory.hpp>

#include <Zydis/Zydis.h>

#include <array>

namespace bjit
{
    // One title instruction of a block, as the translator decoded it.
    struct DecodedInstruction
    {
        bjit::Address Address = 0;
        ZydisDecodedInstruction Instruction{};
        std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> Operands{};
        // Its translation starts with a patch point, where a hook may change anything.
        bool Watched = false;
    };
}
