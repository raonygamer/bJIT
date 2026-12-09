#pragma once

#include "bil/Block.hpp"
#include "lower/Block.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <string>

namespace bjit::lower
{
    // A block as text, for dumps and logs: a line per instruction, each guest instruction's
    // after a line with its address, virtual registers as v and their numbers, the host's
    // by host's names, memory as its bytes' count after where it is, flags registers as f
    // and their numbers: before the instruction that leaves one, and after "by" where one
    // is read. The block's truths come first, a line each. Where source is given, the bIL
    // block lowered, an instruction's operation follows it:
    //
    //   truth v3 = f2 e
    //   ; 0x00011000 hooked
    //   copy [r15+0x0]:4, eax
    //   v2 = call v0, v1    ; %2 = add.i32 %0, %1
    //   f2 = cmp.32 v0, v1
    //   je L0 by f2
    //   exit recorded if ended
    std::string print(const Block& block, const Host& host, const bil::Block* source = nullptr);

    // The instruction at index, as print writes it, without indent.
    std::string printInstruction(const Block& block, const Host& host, std::uint32_t index, const bil::Block* source = nullptr);
}
