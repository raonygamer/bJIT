#pragma once

#include "lower/Block.hpp"
#include "lower/Host.hpp"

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

    // Checks what every stage must leave true of a block for host, and names the first
    // instruction where it is not:
    // - an instruction's operands are those its kind takes, and name registers that exist;
    // - a copy is between registers of one class, or a register and memory or a spill slot;
    // - a virtual register is written before it is read;
    // - a marker and a call name their entries;
    // - a host instruction is one the host has, with operands of the kinds it takes, one
    //   in memory at most, accessed as it accesses them, and writes a register whole or
    //   with its upper bits zeroed;
    // - a host instruction that reads the flags has them as a host instruction before it
    //   left them: no marker, call, exit or copy of the flags since;
    // - an exit taken where a call ended the block follows a call, and an exit as recorded
    //   has a call before it;
    // - the block ends with an exit always taken, the only one.
    // Until a block is placed it has no spill slot; once placed, no virtual register.
    std::expected<void, Violation> verify(const Block& block, const Host& host, bool placed = false);
}
