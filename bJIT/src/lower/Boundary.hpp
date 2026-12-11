#pragma once

#include "bil/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Host.hpp"

#include <bitset>
#include <cstdint>
#include <optional>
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
        // The parts whose homes a call of the host's functions may change: across a call
        // that touches no guest state, those are in the context, and the others stay
        // where they are.
        std::vector<bool> Changed;
        // At an exit by a linked jump: where the next block is entered, so as Entry has it.
        std::vector<Location> Linked;
        // Whether a part stays where it is until something needs it elsewhere, and may be
        // in its home and in the context at once. Plain, it is in one, brought to where
        // Within has it as soon as it is elsewhere: bringing it to either leaves the other
        // stale.
        bool Lazy = false;
    };

    // The contract: the stubs' at entry, where a hook or a watch sees and at a linked exit,
    // and all of it in the context where the block leaves through the dispatcher. Within
    // the block, plain, all of it is in the context too; resident, the general registers
    // stay in their homes. Lazy, a part is brought only where something needs it.
    Boundary boundary(const Host& host, bool resident = false, bool lazy = false);

    // The same made into edges, whose vectors keep what they hold: made again, it
    // allocates nothing once it has been of a host as large.
    void boundary(const Host& host, bool resident, bool lazy, Boundary& edges);

    // The register that the size bytes of guest state at offset in the context are in
    // where at has them, if they are a part that is in its home there.
    std::optional<HostRegister> residentOf(const Host& host, std::span<const Location> at, std::uint32_t offset, std::uint32_t size);

    // Where each part of guest state is at a place in a block as Cover builds it, by the
    // host's homes: in its home, in the context, or in both, which then hold the same.
    // Cover's forms say where they need a part, and what they change.
    // By the host's homes, in their order: a copy, as each exit and landing keeps one, is
    // the bits alone.
    struct Residence
    {
        std::bitset<HomeLimit> Home;
        std::bitset<HomeLimit> Slot;

        friend bool operator==(const Residence&, const Residence&) = default;
    };

    // As a block is entered: every part where the contract has it at entry.
    Residence entered(const Boundary& edge);

    // The part is where to says from here: stored to the context or loaded from it where
    // it was not there, for the bIL operation, if one asks.
    void bring(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::size_t part, Location to, std::uint32_t operation = NoOperation);

    // Every part is where to has it: the homes stored in the host's order, then loaded in
    // its reverse.
    void bring(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::span<const Location> to, std::uint32_t operation = NoOperation);

    // Plain, every part is where the contract has it within the block. Lazy, nothing moves.
    void settle(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::uint32_t operation = NoOperation);
}
