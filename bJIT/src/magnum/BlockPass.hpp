#pragma once

#include "bil/Block.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <span>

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

    // A load of what the block stored at its address, or of the same size and type, a
    // load's of local memory, before: the value stored or loaded, where no store that may
    // overlap it, atomic access, fence, barrier or call comes between. Addresses are values
    // plus constants; those of different values may overlap.
    void forwardMemory(bil::Block& block);

    // Values an op already computes, used in place of the op that recomputes them: the low
    // bits of an extension, truncation or insert; an extension's operand where it is
    // already that wide; and a select's operand where its condition is a constant. Integer
    // ops of constants become the constants they compute, but for those a flag's
    // computation reads, whose idioms name them.
    void simplify(bil::Block& block);

    // Removes setstates whose value nothing reads: those of a slot written again before any
    // read, barrier, side exit or fault raised.
    void eliminateDeadState(bil::Block& block);

    // Removes ops whose value is unused and that do nothing else, and numbers the rest
    // again in order.
    void eliminateDeadOps(bil::Block& block);

    // Puts a barrier before and after the ops of each title instruction at the addresses in
    // isolated, so that no pass forwards anything into them or out of them: those a
    // lowering runs as they are, rather than from their ops. The one before names the
    // slots the instruction reads, the one after those it reads or writes, and both every
    // slot where it may leave the block partway. Those at the addresses in hosted, which a
    // lowering runs as its own instructions with the block's values for the slots values
    // names, are isolated the same way but for those: their barriers name none of them, so
    // that their values flow through the instruction's ops.
    void isolateInstructions(bil::Block& block, std::span<const Address> isolated, std::span<const Address> hosted = {}, std::uint64_t values = 0);

    // The passes every lifted block runs, in order.
    void optimize(bil::Block& block);
}
