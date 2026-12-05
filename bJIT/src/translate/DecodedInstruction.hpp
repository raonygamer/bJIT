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
        // Its translation starts by running its instruction hooks, which may change anything.
        bool Hooked = false;

        // Whether host code may see and change the title's state before it runs: nothing
        // the translation keeps outside the title's registers and memory lives across it.
        bool barrier() const noexcept
        {
            return Watched || Hooked;
        }
    };

    // Whether BlockBuilder::translate always ends the block at the instruction.
    inline bool endsBlock(const ZydisDecodedInstruction& instruction)
    {
        if (instruction.mnemonic == ZYDIS_MNEMONIC_RDTSC || (instruction.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) != 0 || instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR)
        {
            return true;
        }
        switch (instruction.meta.category)
        {
        case ZYDIS_CATEGORY_COND_BR:
        case ZYDIS_CATEGORY_UNCOND_BR:
        case ZYDIS_CATEGORY_CALL:
        case ZYDIS_CATEGORY_RET:
        case ZYDIS_CATEGORY_INTERRUPT:
        case ZYDIS_CATEGORY_SYSCALL:
        case ZYDIS_CATEGORY_SYSTEM:
            return true;
        default:
            return false;
        }
    }
}
