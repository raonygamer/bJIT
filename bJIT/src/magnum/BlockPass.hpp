#pragma once

#include "bil/Block.hpp"

#include <cstdint>
#include <optional>

// Magnum's passes on bIL: each takes a lifted block and leaves an equivalent one, for every
// host's lowering and the interpreter alike. They know no host: what a host's instructions
// make cheap is the lowering's to choose.
//
// Guest state is at its homes where the block is entered, where it leaves, at barriers,
// side exits and faults it raises itself, so the passes keep what those see. An access to
// guest memory that faults stops the thread with the registers as they are found, which
// the passes do not keep.
namespace bjit::magnum
{
    // The operations from a stack's top, as the ones that compute what they do: getstates
    // and setstates of the stack's top and of the bits that say which entries hold a
    // value, and getstateats and setstateats of its entries. For a lowering that keeps
    // no stack of its host's for the guest's, and to say what the operations mean: the
    // block does the same with them and without.
    void expandStackOperations(bil::Block& block);

    // A getstate after a setstate or a getstate of its slot is the value seen there, up to a
    // barrier, a setstateat of its array at an index that is not constant, or a call; a
    // getstateat or setstateat at a constant index, or one bil::indexOf finds computed from
    // a constant, is a getstate or setstate of its slot.
    // A getstateat after a setstateat or getstateat of its array at an index of the same
    // form, as bil::indexOf gives it, is that value, up to a write the index may name: one
    // of another base, a setstate of a slot of the array, a barrier, or a call. What
    // changes a stack from its top may write any of its entries, and writes its top and
    // the bits that say which entries hold a value.
    void forwardState(bil::Block& block);

    // A load of what the block stored at its address, or of the same size and type, a
    // load's of local memory, before: the value stored or loaded, where no store that may
    // overlap it, atomic access, fence, barrier or call comes between. Addresses are values
    // plus constants; those of different values may overlap.
    void forwardMemory(bil::Block& block);

    // Values an operation already computes, used in place of the operation that recomputes them: the low
    // bits of an extension, truncation or insert; an extension's operand where it is
    // already that wide; a select's operand where its condition is a constant; and the bits
    // an extract takes, from where they came through extracts and inserts, and within such
    // a packed word through ors, shifts and extensions, as SAHF reads FNSTSW's codes. Integer
    // operations of constants become the constants they compute, but for those a flag's
    // computation reads, whose idioms name them.
    void simplify(bil::Block& block);

    // An operation that computes what an operation before it computes from the same operands, a pure
    // one, is that operation: its uses become the first's, up to a barrier. Leaves the second for
    // eliminateDeadOperations. Whether it found any.
    bool numberValues(bil::Block& block);

    // Removes setstates whose value nothing reads: those of a slot written again before any
    // read, barrier, side exit or fault raised; and setstateats of an array whose length is
    // a power of two, at an index that a later write reaches as surely, by as wide a value,
    // before anything reads the array. The operations from a stack's top stay, and read
    // the top and the bits that say which entries hold a value.
    void eliminateDeadState(bil::Block& block);

    // Removes operations whose value is unused and that do nothing else, and numbers the rest
    // again in order.
    void eliminateDeadOperations(bil::Block& block);

    // The block entered with value in slot, as whoever runs it checks where it is entered:
    // the getstates of slot that read what the block was entered with are that constant,
    // up to a setstate of slot, an operation that writes slots it does not name, or a
    // barrier. Whether it found any.
    bool assumeEntryState(bil::Block& block, std::uint32_t slot, std::uint64_t value);

    // The block entered with value in slot, as for assumeEntryState: the setstates of slot
    // that store the constant it holds there are removed, up to an operation that writes
    // slots it does not name, or a barrier.
    void eliminateUnchangedState(bil::Block& block, std::uint32_t slot, std::uint64_t value);

    // The constant slot holds where the block leaves by its terminator, entered with
    // entered there, if it is one: the last constant a setstate stored in it, or entered
    // where none did, unless an operation that writes slots it does not name or a barrier
    // comes after.
    std::optional<std::uint64_t> stateAtExit(const bil::Block& block, std::uint32_t slot, std::optional<std::uint64_t> entered);

    // Whether the block has an operation from a stack's top.
    bool hasStackOperations(const bil::Block& block);

    // What optimize leaves of the operations from a stack's top.
    enum class StackOperations : std::uint8_t
    {
        // The state operations they are made of, which the passes then follow: for the
        // interpreter, and for a lowering that keeps no stack of its host's for the
        // guest's.
        Expanded,
        // As they are, for a lowering that takes them on its host's stack.
        Kept
    };

    // The passes every lifted block runs, in order.
    void optimize(bil::Block& block, StackOperations stack = StackOperations::Expanded);
}
