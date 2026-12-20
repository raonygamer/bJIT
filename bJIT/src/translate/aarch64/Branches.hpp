#pragma once

#include "translate/DecodedInstruction.hpp"

#include <cstddef>
#include <optional>
#include <span>

namespace bjit::translate::aarch64
{
    /// @param prefix Instructions through the conditional jump.
    /// @return The comparison whose result the jump can consume.
    inline std::optional<std::size_t> BranchSource(std::span<const DecodedInstruction> prefix)
    {
        const auto& instruction = prefix.back().Instruction;
        const auto jump = instruction.mnemonic;
        for (auto i = prefix.size() - 1; i-- > 0;)
        {
            const auto& ins = prefix[i];
            if (ins.Ruled || ins.IsBarrier())
                break;
            switch (ins.Instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_COMISS:
            case ZYDIS_MNEMONIC_UCOMISS:
                return i;
            case ZYDIS_MNEMONIC_SUB:
            case ZYDIS_MNEMONIC_DEC:
                // Equal subtraction inputs fix every arithmetic flag. DEC
                // has the same zero result but retains its incoming carry.
                if (jump == ZYDIS_MNEMONIC_JZ && i + 2 == prefix.size() &&
                    ins.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ins.Operands[0].size == 32)
                    return i;
                return std::nullopt;
            case ZYDIS_MNEMONIC_CMP:
                // Only an adjacent CMP can keep both inputs and NZCV until
                // the exit. Parity has no corresponding AArch64 condition.
                if (jump == ZYDIS_MNEMONIC_JZ ||
                    (i + 2 == prefix.size() && instruction.opcode >= 0x70 && instruction.opcode <= 0x8F &&
                     jump != ZYDIS_MNEMONIC_JP && jump != ZYDIS_MNEMONIC_JNP))
                    return i;
                return std::nullopt;
            case ZYDIS_MNEMONIC_TEST:
                if (jump == ZYDIS_MNEMONIC_JZ || jump == ZYDIS_MNEMONIC_JNZ || jump == ZYDIS_MNEMONIC_JBE || jump == ZYDIS_MNEMONIC_JNBE)
                    return i;
                if (ins.Operands[0].size == 32 && (jump == ZYDIS_MNEMONIC_JS || jump == ZYDIS_MNEMONIC_JNS || jump == ZYDIS_MNEMONIC_JL ||
                                                   jump == ZYDIS_MNEMONIC_JNL || jump == ZYDIS_MNEMONIC_JLE || jump == ZYDIS_MNEMONIC_JNLE))
                    return i;
                return std::nullopt;
            // These leave EFLAGS, NZCV and the reserved result register intact.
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
