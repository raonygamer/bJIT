#pragma once

#include "lower/Block.hpp"

#include <cstdint>

namespace bjit::lower::amd64
{
    // Stacking's other version: has the x87 values of a placed block on the host's x87
    // stack as the plain one does, and keeps each there from the instruction that makes
    // it to those that read it. See docs/lowering.md.
    //
    // A value is on the stack or in its slot, never both. An instruction reads one that
    // is on the stack from there: in place where it is where the instruction takes it and
    // nothing reads it after, as a copy of its register otherwise. What an instruction
    // makes stays on the stack. A value nothing reads again is dropped, and the stack is
    // emptied, the values still read stored to their slots, before whatever needs it
    // empty or reads a value in its slot: a call, an exit, a label, an instruction that
    // may go on elsewhere, and a marker a hook or a watch may run at.
    //
    // Whether a value is read again is told by the block's order, which holds where every
    // jump goes forward. False, with the block as it was, where one does not: the plain
    // version's then.
    bool keepOnStack(Block& block, std::uint32_t& slots);
}
