#pragma once

#include "lower/Block.hpp"
#include "lower/Failure.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <expected>

namespace bjit::lower
{
    // A block with its instructions in the order Schedule chose, and how many of
    // Dependence's groups it moved from where Cover left them.
    struct Scheduled
    {
        Block Code;
        std::uint32_t Groups = 0;
        std::uint32_t Moved = 0;
    };

    // Orders the block's instructions, by Dependence alone; see docs/lowering.md. The
    // plain version, with reordered false: the order Cover left, which is bIL's. With
    // reordered, the instruction that leaves a flags register goes right before the read
    // that names it, where nothing it is ordered before stands between, so that Settle
    // finds the host's flags still that register. It fails where the order it made does
    // not hold by Dependence, which is its own defect.
    std::expected<Scheduled, Failure> schedule(Block block, const Host& host, bool reordered);
}
