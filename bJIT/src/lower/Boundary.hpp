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
        // At an exit to a computed address, a return among them: where every block that
        // the indirect branch table or a return frame reaches is entered, which has the
        // guest's stack in the context.
        std::vector<Location> Computed;
        // Whether a part stays where it is until something needs it elsewhere, and may be
        // in its home and in the context at once. Plain, it is in one, brought to where
        // Within has it as soon as it is elsewhere: bringing it to either leaves the other
        // stale.
        bool Lazy = false;
        // The parts that are moved, not copied: in one place only, lazy or not, and
        // brought to where Within has them as soon as they are elsewhere, as plain. The
        // guest's stack in the host's, which nothing reads by its bytes there.
        std::vector<bool> Moved;
        // How many of the guest's x87 entries, from its top, the host's stack holds where
        // the block is entered, a part of RegisterClass::FloatStack in its home; and how
        // many it holds once the block has made it so, before its first operation: more
        // where the block reaches entries below those, which it then loads.
        std::uint8_t EntryDepth = 0;
        std::uint8_t Depth = 0;
    };

    // Where a block has the guest's stack that the host keeps in one of its own, a part
    // of RegisterClass::FloatStack. Wherever the part is in its home, the host's stack
    // holds the guest's entries from the top, so many of them as the place's depth says,
    // ST(i) entry i, and nothing else; the context holds the others, and its FPUTop is
    // the guest's top plus that depth. In the context, it holds all of it, as the guest
    // has it, and the host's is empty, as the host's convention has it at every call.
    enum class StackResidence : std::uint8_t
    {
        // In the context at every edge and within.
        Context,
        // In the host's at linked edges, the block's entry's depth of it, through a block
        // that does not touch it.
        Passed,
        // In the host's at the block's entry, and in the context from there: stored where
        // the block starts, and in the context where it goes on to another.
        Stored,
        // In the host's at linked edges and within a block that computes on it in place,
        // the depth changing as the block pushes and pops.
        Resident
    };

    // The contract: at entry, at a linked exit, and within a block that keeps the stack
    // in the host's, the guest's stack where stack says, with entered entries of it in the
    // host's at entry and depth before the block's first operation; everything else in the
    // context where the block leaves through the dispatcher, to a computed address, or
    // where a hook or a watch sees it. Within the block, plain, all of it is in the context
    // too; resident, the general registers stay in their homes. Lazy, a part is brought
    // only where something needs it.
    // Where unsafe, handlers that touch no guest state and hooks find the guest's stack
    // where the block keeps it, see setUnsafeX87.
    Boundary boundary(const Host& host, bool resident = false, bool lazy = false, StackResidence stack = StackResidence::Context, std::uint8_t entered = 0, std::uint8_t depth = 0, bool unsafe = false);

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
        // How many of the guest's entries the host's stack holds where the stack's part is
        // in its home: the depth there, which the block's pushes and pops change.
        std::uint8_t Depth = 0;

        friend bool operator==(const Residence&, const Residence&) = default;
    };

    // As a block is entered: every part where the contract has it at entry.
    Residence entered(const Boundary& edge);

    // How many of the guest's entries the host's stack holds as held has the parts: the
    // depth where the stack's part is in its home, and none where it is in the context or
    // the host keeps no stack of the guest's.
    std::uint8_t depthOf(const Host& host, const Residence& held);

    // The part is where to says from here: stored to the context or loaded from it where
    // it was not there, for the bIL operation, if one asks.
    void bring(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::size_t part, Location to, std::uint32_t operation = NoOperation);

    // Every part is where to has it: the homes stored in the host's order, then loaded in
    // its reverse.
    void bring(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::span<const Location> to, std::uint32_t operation = NoOperation);

    // Plain, every part is where the contract has it within the block. Lazy, nothing moves.
    void settle(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::uint32_t operation = NoOperation);
}
