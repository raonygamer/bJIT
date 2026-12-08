#pragma once

#include "lower/amd64/BlockSelector.hpp"

#include <bjit/TranslationRule.hpp>

#include <asmjit/x86.h>

#include <optional>
#include <span>

// Title instructions the host runs as its own in a lowered block: SSE, MMX and x87 ones,
// whose state translated code keeps in the host's registers, and string instructions.
namespace bjit
{
    // decoded as the host's instruction of the same kind, its general registers and memory
    // the title's; none where it uses state the block does not hold as values, such as a
    // segment other than the flat ones or a general register it names implicitly.
    std::optional<lower::amd64::HostInstruction> hostForm(const DecodedInstruction& decoded, bool based);

    // Encodes decoded, an x87, MMX or SSE instruction hostForm took, into assembler as the
    // host's: its visible operands that are general registers or memory are those in
    // operands, host registers and memory as the block's code reaches them. False where it
    // does not encode so, which hostForm checked.
    bool encodeHosted(const DecodedInstruction& decoded, std::span<const asmjit::Operand> operands, asmjit::x86::Assembler& assembler);
}
