#pragma once

#include "lower/Block.hpp"
#include "lower/Failure.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <expected>

namespace bjit::lower
{
    // A block whose reads of flags registers are each of the flags that stand where they
    // are, and what was done of them.
    struct Settled
    {
        Block Code;
        // The reads left of the flags themselves.
        std::uint32_t Kept = 0;
        // The reads made of a value instead: the host's test of the register that holds
        // the condition, then the instruction by what the test leaves.
        std::uint32_t Tested = 0;
        // The values made for them, where no truth of the block's had one: each where
        // its flags register is left.
        std::uint32_t Made = 0;
        // The instructions that need a flags register whole where the flags are no longer
        // it, restored before each from a value made where it is left.
        std::uint32_t Restored = 0;
    };

    // Decides where each read of a flags register reads its condition from; see
    // docs/lowering.md. The plain version, with kept false: every one from a value. With
    // kept, one whose register is still what the host's flags hold reads the flags. It
    // fails where an instruction that names no flags register would read the flags of a
    // test it adds, which is a form's defect.
    std::expected<Settled, Failure> settle(Block block, const Host& host, bool kept);
}
