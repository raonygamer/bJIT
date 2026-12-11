#pragma once

#include "bil/Block.hpp"
#include "lower/Block.hpp"

#include <optional>
#include <span>

// The sinking pass: before Cover, a block's status flags computed as late as its
// operations allow, so that what computes between them and their reader does not find
// them in the host's flags.
namespace bjit::lower
{
    // A copy of code with each flagsof, and the setstate of a flags slot right after it
    // that stores it, moved down past the last operation that may change the host's
    // flags before the first that reads it or may see it: one that reads the value, one
    // that gets or sets that slot, a barrier, one that may leave or access the guest's
    // memory, or the first operation of an instruction that is hooked or watched. Both
    // only compute and write state nothing they pass reads, so the block does as it did.
    // None where nothing moves.
    std::optional<bil::Block> sink(const bil::Block& code, std::span<const Marker> markers);
}
