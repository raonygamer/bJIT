#pragma once

#include "lower/Block.hpp"

#include <cstdint>

namespace bjit::lower::amd64
{
    // Has the x87 values of a placed block on the host's x87 stack: each instruction of
    // x87 values, whose operands Placement left as the values' spill slots, becomes the
    // stack's instructions. See docs/lowering.md.
    //
    // The plain version: every value an instruction reads is pushed from its slot, and the
    // one it writes is popped into its slot, so the stack is empty before each instruction
    // and after. A slot's cell holds an f80 as the stack's instructions read and write
    // one, in its first 10 bytes. Kept, the values stay on the stack between instructions
    // where the block allows it: StackKeeping's version, with this one under it.
    //
    // The stack exchanges an integer with memory alone. One a general register holds is
    // pushed from the slot of the value it becomes, and one a general register is to hold
    // is popped into a slot of Stacking's own, the block's last, added to slots the first
    // time one is needed.
    void stack(Block& block, std::uint32_t& slots, bool kept, bool exchangedInContext);
}
