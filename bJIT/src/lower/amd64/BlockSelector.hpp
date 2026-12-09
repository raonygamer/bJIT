#pragma once

#include "bil/Block.hpp"
#include "lower/amd64/MachineCode.hpp"
#include "translate/HostFeatures.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

// A whole block of bIL, after Magnum's passes, into host instructions on virtual registers:
// see docs/bil-proposal.md, "amd64 back end".
//
// Guest registers are values like any other within the block: a getstate the passes left
// is the value at the block's start, or after a barrier, which a copy takes from its home,
// and a setstate makes a value the slot's current one, which a copy puts home where the
// block leaves, at a barrier and before an instruction the generic lowering runs. Patterns take trees
// of operations into host instructions as the per-instruction selector's do.
//
// RFLAGS holds the guest's flags: each guest instruction's host code leaves the flags it
// writes as the guest's instruction does, and code the allocator adds leaves them alone.
// Where a host instruction sets a flag the guest's does not, or not to the same value,
// that flag must not be read before it is written again; selection tracks which value
// RFLAGS holds for each flag, and where one is read or must be home that RFLAGS does not
// hold, it fails, naming the guest instruction whose code changed it.
namespace bjit::lower::amd64
{
    struct BlockInstruction
    {
        Address Source = 0;
        // A hook or watch runs before it, with guest state at its homes.
        bool Barrier = false;
        // It is run as the per-instruction lowering runs it; its operations are between barriers.
        bool GenericLowering = false;
        // A string instruction as Lifter::string lifts it, which the selector takes whole
        // from its operations, as lift::matchString finds them after the passes, or fails.
        bool String = false;
        // The address after it.
        Address Next = 0;
    };

    // Whether the block selector may take the guest instruction whose operations are block.Operations[first]
    // up to end, as lifted: every operation is of a kind it has patterns for.
    bool selectable(const bil::Block& block, std::uint32_t first, std::uint32_t end) noexcept;

    // Selects block, whose operations come from instructions, into code, with what features the
    // host has. Where it cannot, returns the index of the
    // instruction to give the generic lowering instead.
    std::optional<std::uint32_t> selectBlock(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, const HostFeatures& features, MachineBlock& code);
}
