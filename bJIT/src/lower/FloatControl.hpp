#pragma once

#include "lower/Block.hpp"
#include "lower/Host.hpp"

namespace bjit::lower
{
    // Has the host's control registers hold what each instruction needs of them. A block's
    // edges have the guest's values there, as Boundary's copies leave them; a call, and an
    // exit always taken, run the host's code, which needs the host's own.
    //
    // The plain version loads the host's own before every instruction that needs them,
    // whatever the registers held: a call whose handler Cover has need them, which is
    // every call but one that computes integers alone under a lazy contract. An exit taken where a call ended the block leaves with
    // its call's.
    void writeControls(Block& block, const Host& host);
}
