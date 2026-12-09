#pragma once

#include "lower/Block.hpp"

#include <cstdint>
#include <vector>

namespace bjit::lower
{
    // Where each of a block's virtual registers is while the block runs: for now, always a
    // spill slot of the block's frame, a cell as the interpreter has them, by its number.
    struct Placement
    {
        std::vector<std::uint32_t> Slot;
        std::uint32_t SlotCount = 0;
    };

    // The plain version: every virtual register in a spill slot of its own.
    Placement place(const Block& block);
}
