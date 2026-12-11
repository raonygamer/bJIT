#pragma once

#include "lower/Block.hpp"
#include "lower/Host.hpp"

namespace bjit::lower
{
    // Has the host's control registers hold what each instruction needs of them. A block's
    // edges have the guest's values there, as Boundary's copies leave them; a call, and an
    // exit always taken, run the host's code, which needs the host's own.
    //
    // Plain, it loads the host's own before every instruction that needs them, whatever
    // the registers held: a call whose handler Cover has need them, which is every call
    // but one that computes integers alone under a lazy contract. An exit taken where a
    // call ended the block leaves with its call's.
    //
    // With known, it loads one only where the register may hold something else: the
    // host's own stays from its load until a copy writes the register, a label, or an
    // instruction a hook or a watch may see. A call leaves the control registers as it
    // found them, by the host's convention.
    //
    // With left, an exit by the stubs' leave with no call before it, ExitCode::Stopped,
    // Dispatched and Stop, needs none: the leave loads the host's own.
    void writeControls(Block& block, const Host& host, bool known = false, bool left = false);
}
