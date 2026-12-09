#pragma once

#include "bil/Block.hpp"

#include <bjit/Error.hpp>

namespace bjit::bil
{
    // Checks that block is well formed: every operand an earlier operation's result, every type
    // as its opcode takes, every slot in the layout, and one terminator, last. Fails with
    // InvalidArgument naming the first operation that is not.
    Result<void> verify(const Block& block);
}
