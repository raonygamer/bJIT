#pragma once

#include "translate/DecodedInstruction.hpp"

#include <cstddef>
#include <optional>
#include <span>

namespace bjit::translate::aarch64
{
    /// @param prefix Instructions through the conditional jump.
    /// @return The integer comparison whose result the jump can consume.
    inline std::optional<std::size_t> IntegerComparison(std::span<const DecodedInstruction> prefix)
    {
        const auto jump = prefix.back().Instruction.mnemonic;
        if (jump != ZYDIS_MNEMONIC_JZ && jump != ZYDIS_MNEMONIC_JNZ)
            return std::nullopt;
        for (auto i = prefix.size() - 1; i-- > 0;)
        {
            const auto& ins = prefix[i];
            if (ins.Ruled || ins.IsBarrier())
                break;
            switch (ins.Instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_CMP:
                if (jump == ZYDIS_MNEMONIC_JZ)
                    return i;
                return std::nullopt;
            case ZYDIS_MNEMONIC_TEST:
                return i;
            // These leave both EFLAGS and the reserved result register intact.
            case ZYDIS_MNEMONIC_PUSH:
            case ZYDIS_MNEMONIC_POP:
            case ZYDIS_MNEMONIC_MOV:
            case ZYDIS_MNEMONIC_LEA:
            case ZYDIS_MNEMONIC_MOVAPS:
            case ZYDIS_MNEMONIC_MOVSS:
                break;
            default:
                return std::nullopt;
            }
        }
        return std::nullopt;
    }
}
