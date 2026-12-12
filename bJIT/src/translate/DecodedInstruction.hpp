#pragma once

#include <bjit/translate/Rule.hpp>

#include <Zydis/Zydis.h>

#include <array>

/// @file
/// What translation needs besides DecodedInstruction, which is public, for translation rules:
/// see <bjit/translate/Rule.hpp>.

namespace bjit::translate
{
    /// The flags the guest's code passes from one instruction to the next: the direction flag
    /// and the system ones are kept by every translation.
    inline constexpr ZydisAccessedFlagsMask ArithmeticFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_AF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;

    /// Whether BlockBuilder::Translate always ends the block at the instruction.
    ///
    /// @param instruction The decoded instruction.
    /// @return True for branches, calls, returns, interrupts, system and privileged
    ///         instructions, far branches and RDTSC.
    inline bool EndsBlock(const ZydisDecodedInstruction& instruction)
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
