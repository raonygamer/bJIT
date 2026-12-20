#pragma once

#include "translate/DecodedInstruction.hpp"

#include <cstddef>
#include <optional>
#include <span>

namespace bjit::translate::aarch64
{
    /// @param ins Instruction scheduled between a comparison and its consumer.
    /// @return Whether the move leaves EFLAGS, NZCV and the saved result intact.
    inline bool PreservesComparison(const DecodedInstruction& ins)
    {
        if (ins.Ruled || ins.IsBarrier())
            return false;
        switch (ins.Instruction.mnemonic)
        {
        case ZYDIS_MNEMONIC_PUSH:
        case ZYDIS_MNEMONIC_POP:
        case ZYDIS_MNEMONIC_MOV:
        case ZYDIS_MNEMONIC_LEA:
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVSS:
            return true;
        default:
            return false;
        }
    }

    /// @param jump Sign check for an unsigned conversion.
    /// @param add A non-popping correction that leaves the FP mapping unchanged.
    /// @return Whether the branch skips exactly this memory FADD.
    inline bool SkipsFloatAdd(const DecodedInstruction& jump, const DecodedInstruction& add)
    {
        return jump.Instruction.mnemonic == ZYDIS_MNEMONIC_JNL && add.Instruction.mnemonic == ZYDIS_MNEMONIC_FADD &&
               add.Operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY && !jump.IsBarrier() && !jump.Ruled &&
               !add.IsBarrier() && !add.Ruled && !add.Rewritten && jump.GetNextAddress() == add.Address &&
               jump.Operands[0].imm.value.s == add.Instruction.length;
    }

    /// @param jump Conditional branch immediately preceding the move.
    /// @param move Candidate for a select or a guarded memory access.
    /// @return Whether the two paths rejoin after a single word assignment.
    inline bool SkipsAssignment(const DecodedInstruction& jump, const DecodedInstruction& move)
    {
        if (jump.Instruction.meta.category != ZYDIS_CATEGORY_COND_BR ||
            jump.IsBarrier() || jump.Ruled || move.IsBarrier() || move.Ruled || move.Rewritten ||
            jump.GetNextAddress() != move.Address || jump.Operands[0].imm.value.s != move.Instruction.length)
            return false;
        const auto& dst = move.Operands[0];
        const auto& src = move.Operands[1];
        const auto word = [](const ZydisDecodedOperand& arg)
        {
            return arg.type == ZYDIS_OPERAND_TYPE_REGISTER && arg.reg.value >= ZYDIS_REGISTER_EAX && arg.reg.value <= ZYDIS_REGISTER_EDI;
        };
        const auto op = move.Instruction.mnemonic;
        // Arithmetic needs an additional liveness check at the join.
        if (op == ZYDIS_MNEMONIC_INC)
            return word(dst);
        if (op == ZYDIS_MNEMONIC_ADD)
            return word(dst) && (word(src) || src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
        if (op == ZYDIS_MNEMONIC_XOR)
            return word(dst) && word(src) && dst.reg.value == src.reg.value;
        const bool scalar = op == ZYDIS_MNEMONIC_MOVSS;
        if (!scalar && op != ZYDIS_MNEMONIC_MOV)
            return false;
        if (src.type == ZYDIS_OPERAND_TYPE_MEMORY)
            return src.size == 32 && (scalar || word(dst));
        // Stack forwarding can stash a store for a later load. Such
        // a load must never use a stash from the path that skipped it.
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY)
            return dst.size == 32 && dst.mem.base != ZYDIS_REGISTER_ESP && dst.mem.base != ZYDIS_REGISTER_EBP &&
                   (scalar || word(src) || src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
        return !scalar && word(dst) && (word(src) || src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
    }

    /// @param prefix Instructions through the conditional jump.
    /// @return The comparison whose result the jump can consume.
    inline std::optional<std::size_t> BranchSource(std::span<const DecodedInstruction> prefix)
    {
        const auto& instruction = prefix.back().Instruction;
        const auto jump = instruction.mnemonic;
        bool conversion = false;
        for (auto i = prefix.size() - 1; i-- > 0;)
        {
            const auto& ins = prefix[i];
            if (PreservesComparison(ins))
                continue;
            if (ins.Ruled || ins.IsBarrier())
                break;
            // The sign test can precede the conversion and independent
            // integer loads. Only rely on the TEST result across this gap.
            const auto op = ins.Instruction.mnemonic;
            if (jump == ZYDIS_MNEMONIC_JNL && (op == ZYDIS_MNEMONIC_FILD || op == ZYDIS_MNEMONIC_MOVZX || op == ZYDIS_MNEMONIC_MOVSX))
            {
                conversion = true;
                continue;
            }
            if (conversion && op != ZYDIS_MNEMONIC_TEST)
                return std::nullopt;
            switch (op)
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
                // A scheduled move may replace either input. NZCV and the
                // subtraction result survive. Parity has no NZCV condition.
                if (instruction.opcode >= 0x70 && instruction.opcode <= 0x8F &&
                    jump != ZYDIS_MNEMONIC_JP && jump != ZYDIS_MNEMONIC_JNP)
                    return i;
                return std::nullopt;
            case ZYDIS_MNEMONIC_TEST:
                if (jump == ZYDIS_MNEMONIC_JZ || jump == ZYDIS_MNEMONIC_JNZ || jump == ZYDIS_MNEMONIC_JBE || jump == ZYDIS_MNEMONIC_JNBE)
                    return i;
                if (ins.Operands[0].size == 32 && (jump == ZYDIS_MNEMONIC_JS || jump == ZYDIS_MNEMONIC_JNS || jump == ZYDIS_MNEMONIC_JL ||
                                                   jump == ZYDIS_MNEMONIC_JNL || jump == ZYDIS_MNEMONIC_JLE || jump == ZYDIS_MNEMONIC_JNLE))
                    return i;
                return std::nullopt;
            default:
                return std::nullopt;
            }
        }
        return std::nullopt;
    }
}
