#pragma once

#include "lower/Block.hpp"
#include "lower/Failure.hpp"
#include "lower/Host.hpp"
#include "lower/Liveness.hpp"
#include "lower/Placement.hpp"

#include <expected>

namespace bjit::lower
{
    // Placement with the virtual registers in registers of the host's: the block walked
    // once, in order, each live virtual register in a temporary of the host's, in a home,
    // or in its spill slot, and each instruction's operands given registers where it is.
    //
    // A virtual register read is in a temporary, loaded from its slot where it was in
    // none; one written takes a temporary. With none free, a virtual register that the
    // instruction does not name gives its up, stored to its slot first unless the slot
    // holds it already or nothing reads it again. One that nothing reads again gives its
    // temporary up with no store.
    //
    // A copy from a home whose register holds its part whole makes no instruction: the
    // virtual register is the home, until an instruction writes the home, which finds it
    // a temporary or stores it to its slot first. A call writes the homes the host's
    // convention does not keep, and a hooked or watched instruction every home.
    //
    // Where the block's ways part or meet, each has the same: before an instruction that
    // may go on at a label, the virtual registers live at the label are stored, and past
    // a label every one is in its slot. A call takes its operands from slots and leaves
    // its result in one, with nothing in a temporary across it.
    //
    // With targeted, a virtual register whose last read is a copy to a home is written in
    // that home, where Liveness has the home free from the write to the copy and no other
    // virtual register still read is the home; the copy then makes no instruction.
    // Without it, every virtual register written is in a temporary.
    //
    // With kept, a virtual register in a temporary that the host's convention keeps
    // stays there across a call, one that is a home the call changes goes to such a
    // temporary where one is free, and a virtual register read after a call takes such
    // a temporary by choice. Without it, nothing is in a temporary across a call.
    //
    // With borrowed, a virtual register that would take a temporary takes a home where
    // nothing needs the home's guest value from where the register is written to where
    // it is last read, nothing else names the home in between, and no virtual register
    // written in between ends in it: LoweringOptimization::Borrowed.
    //
    // With remade, a virtual register written once, by a host instruction that makes it
    // of an immediate alone and leaves the flags, is made again by that instruction where
    // it is read from nowhere else, rather than stored and loaded; it is stored only for
    // a call to take: LoweringOptimization::Remade.
    //
    // A spill slot is a virtual register's own, and the frame has slots only for those
    // that are ever stored. The instructions added are copies, which leave the flags.
    std::expected<Placed, Failure> allocate(const Block& block, const Host& host, const Liveness& liveness, bool targeted = true, bool kept = true, bool borrowed = true, bool remade = true);
}
