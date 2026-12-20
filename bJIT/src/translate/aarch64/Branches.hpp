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
        const auto& instruction = prefix.back().Instruction;
        const auto jump = instruction.mnemonic;
        // Only an adjacent CMP can keep both inputs and NZCV until
        // the exit. Parity has no corresponding AArch64 condition.
        if (prefix.size() > 1 && instruction.opcode >= 0x70 && instruction.opcode <= 0x8F && jump != ZYDIS_MNEMONIC_JP && jump != ZYDIS_MNEMONIC_JNP)
        {
            const auto& prev = prefix[prefix.size() - 2];
            if (prev.Instruction.mnemonic == ZYDIS_MNEMONIC_CMP && prev.Operands[0].size == 32 && !prev.IsBarrier() && !prev.Ruled)
                return prefix.size() - 2;
        }
        const bool zero = jump == ZYDIS_MNEMONIC_JZ || jump == ZYDIS_MNEMONIC_JNZ || jump == ZYDIS_MNEMONIC_JBE || jump == ZYDIS_MNEMONIC_JNBE;
        if (!zero && jump != ZYDIS_MNEMONIC_JS && jump != ZYDIS_MNEMONIC_JNS && jump != ZYDIS_MNEMONIC_JL && jump != ZYDIS_MNEMONIC_JNL &&
            jump != ZYDIS_MNEMONIC_JLE && jump != ZYDIS_MNEMONIC_JNLE)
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
                if (zero || ins.Operands[0].size == 32)
                    return i;
                return std::nullopt;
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
