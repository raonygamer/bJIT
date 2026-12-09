#pragma once

#include "lower/Host.hpp"

#include <cstdint>
#include <vector>

namespace bjit::lower
{
    // Where a part of guest state that has a home is.
    enum class Location : std::uint8_t
    {
        // In its register of the host's.
        Home,
        // In the thread's context.
        Slot
    };

    // The contract at a block's edges: for each of the host's homes, in their order, where
    // its part of guest state is. What has no home is in the context throughout.
    struct Boundary
    {
        // Where the block is entered.
        std::vector<Location> Entry;
        // Between its edges, where its instructions find it.
        std::vector<Location> Within;
        // At an instruction a hook or a watch may see.
        std::vector<Location> Seen;
        // At an exit through the dispatcher.
        std::vector<Location> Dispatched;
    };

    // The plain contract: the stubs' at entry and where a hook or a watch sees, all of it in
    // the context within the block and where it leaves through the dispatcher.
    Boundary boundary(const Host& host);
}
