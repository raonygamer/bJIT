#pragma once

#include "lower/Block.hpp"
#include "lower/Failure.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <expected>

namespace bjit::lower
{
    // A block with every virtual register given its place: its instructions name registers
    // of the host's and spill slots only, SlotCount of them, each a cell as the
    // interpreter has them.
    struct Placed
    {
        Block Code;
        std::uint32_t SlotCount = 0;
    };

    // The plain version: every virtual register in a spill slot of its own, whatever its
    // class. A host instruction's operands are in the host's temporaries while it runs,
    // copied from their slots before it where it reads them and to their slots after it
    // where it writes them; a copy goes through one; a call takes the slots themselves.
    std::expected<Placed, Failure> place(const Block& block, const Host& host);
}
