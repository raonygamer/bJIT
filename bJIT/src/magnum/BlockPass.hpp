#pragma once

#include "bil/Block.hpp"

// Magnum's passes on bIL: each takes a lifted block and leaves an equivalent one, for every
// host's lowering and the interpreter alike.
//
// Title state is at its homes where the block is entered, where it leaves, at barriers,
// side exits and faults it raises itself, so the passes keep what those see. An access to
// title memory that faults stops the thread with the registers as they are found, which
// the passes do not keep.
namespace bjit::magnum
{
    // A getstate after a setstate or a getstate of its slot is the value seen there, up to a
    // barrier, a setstateat of its array at an index that is not constant, or a call; a
    // getstateat or setstateat at a constant index is a getstate or setstate of its slot.
    void forwardState(bil::Block& block);

    // Removes setstates whose value nothing reads: those of a slot written again before any
    // read, barrier, side exit or fault raised.
    void eliminateDeadState(bil::Block& block);

    // Removes ops whose value is unused and that do nothing else, and numbers the rest
    // again in order.
    void eliminateDeadOps(bil::Block& block);

    // The passes every lifted block runs, in order.
    void optimize(bil::Block& block);
}
