#pragma once

#include "magnum/StackForwarding.hpp"

#include <Zydis/Zydis.h>
#include <asmjit/x86.h>

#include <cstdint>

// Magnum's rewrites in amd64 code, with the guest's state where amd64/Registers.hpp of the
// translation keeps it: the stash registers are XMM12 to XMM15, and XMM9 to XMM11 scratch.
// Moves between registers leave the guest's flags alone.
namespace bjit::magnum::amd64
{
    // Copies the value the store just wrote from source, a general or XMM register or an
    // immediate, into stash register stash.
    void stash(asmjit::x86::Assembler& assembler, std::uint8_t stash, const ZydisDecodedOperand& source);

    // Builds the 16-byte load of destination from [ESP + displacement] from the stash
    // registers and 4-byte loads of the other lanes, which the host forwards from any store:
    // lanes 0 and 1 are interleaved into the destination, lanes 2 and 3 into XMM10, which
    // then fills its high half.
    void rebuild(asmjit::x86::Assembler& assembler, const StackForwarding::Action& action, ZydisRegister destination, std::int32_t displacement);
}
