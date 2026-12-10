#pragma once

#include "bil/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Host.hpp"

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
        // The parts that are moved, not copied: in one place only, lazy or not, and
        // brought to where Within has them as soon as they are elsewhere, as plain. The
        // guest's stack in the host's, which nothing reads by its bytes there.
        std::vector<bool> Moved;
    };

    // Where a block has the guest's stack that the host keeps in one of its own, a part
    // of RegisterClass::FloatStack.
    enum class StackResidence : std::uint8_t
    {
        // In the context at every edge and within: the stubs do not carry it.
        Context,
        // In the host's at the stubs' edges, and through a block that does not touch it.
        Passed,
        // In the host's at the stubs' edges, and in the context within a block that
        // touches it: stored where the block starts, loaded where it goes on to another.
        Stored,
        // In the host's at the stubs' edges and within a block that computes on it in
        // place.
        Resident
    };

    // The contract: the stubs' at entry, where a hook or a watch sees and at a linked exit,
    // and all of it in the context where the block leaves through the dispatcher. Within
    // the block, plain, all of it is in the context too; resident, the general registers
    // stay in their homes. Lazy, a part is brought only where something needs it. The
    // guest's stack is where stack says.
    Boundary boundary(const Host& host, bool resident = false, bool lazy = false, StackResidence stack = StackResidence::Context);

    // The stack of the block's layout that the host has a home for, a part of
    // RegisterClass::FloatStack: the one whose entries are where the home's bytes are.
    // None where the host has no such home, or the layout no such stack.
    const bil::SlotArray* stackOf(const bil::Block& code, const Host& host);

    // Whether the operation, one of guest state, names a slot of the stack's: one of its
    // entries, its top, or which of them hold a value.
    bool namesStack(const bil::Operation& operation, const bil::SlotArray& stack);

    // Whether the block touches the guest's stack that the host has a home for, or
    // computes with the values that are on the host's: an operation of a type whose
    // values are the stack's registers, or one that reads or writes the stack's entries,
    // its top or which of them hold a value. False where the host has no such home.
    bool touchesStack(const bil::Block& code, const Host& host);

    // The register that the size bytes of guest state at offset in the context are in
    // where at has them, if they are a part that is in its home there.
    std::optional<HostRegister> residentOf(const Host& host, std::span<const Location> at, std::uint32_t offset, std::uint32_t size);

    // Where each part of guest state is at a place in a block as Cover builds it, by the
    // host's homes: in its home, in the context, or in both, which then hold the same.
    // Cover's forms say where they need a part, and what they change.
    struct Residence
    {
        std::vector<bool> Home;
        std::vector<bool> Slot;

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
