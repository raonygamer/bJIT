#pragma once

#include "lower/Block.hpp"

#include <cstdint>
#include <expected>
#include <string>

namespace bjit::lower
{
    // What does not hold of a block, and the instruction it does not hold at.
    struct Violation
    {
        std::uint32_t Instruction = 0;
        std::string Reason;
    };

    // Checks what every stage must leave true of a block, and names the first instruction
    // where it is not:
    // - an instruction's operands are those its kind takes, and name registers that exist;
    // - a copy is between registers of one class, or a register and memory;
    // - a virtual register is written before it is read;
    // - a marker and a call name their entries;
    // - an exit taken where a call ended the block follows a call, and an exit as recorded
    //   has a call before it;
    // - the block ends with an exit always taken, the only one.
    std::expected<void, Violation> verify(const Block& block);
}
