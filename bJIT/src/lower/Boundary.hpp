#pragma once

#include "lower/Builder.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <span>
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
        // At an exit by a linked jump: where the next block is entered, so as Entry has it.
        std::vector<Location> Linked;
    };

    // The plain contract: the stubs' at entry, where a hook or a watch sees and at a linked
    // exit, all of it in the context within the block and where it leaves through the
    // dispatcher.
    Boundary boundary(const Host& host);

    // Brings each part of guest state from where from has it to where to has it, for the
    // bIL operation, if one asks: the homes stored in the host's order, then loaded in its
    // reverse, the flags first stored and last loaded.
    void synchronize(Builder& out, const Host& host, std::span<const Location> from, std::span<const Location> to, std::uint32_t operation = NoOperation);
}
