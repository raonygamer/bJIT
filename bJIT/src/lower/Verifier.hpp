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

    // How far the stages have taken a block: each holds what the ones before it do.
    enum class BlockStage : std::uint8_t
    {
        // Out of Cover: a conditional instruction may name a flags register that the
        // host's flags no longer are where it reads.
        Covered,
        // Out of Settle: one that names a flags register reads the flags that stand.
        Settled,
        // Out of Placement: no virtual register is an operand, and spill slots are. An
        // x87 value is its slot, as an operand of the instructions of such values.
        Placed,
        // Out of Stacking: no instruction is of x87 values, which are on the host's x87
        // stack where its instructions compute them.
        Stacked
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
    //   left them: no marker, call, exit, label or copy of the flags since. One that names
    //   a flags register is conditional, and reads what one instruction before it, and no
    //   other, left by that name; settled, the host's flags are still that where it reads;
    // - a truth is of a general register, a flags register and a condition of the host's;
    // - a host instruction that accesses the guest's memory does so at the address an i32
    //   holds, and names its landing, a label after it; no other instruction names one;
    // - a label is bound once, and something goes to it: the instruction before it, or one
    //   that names it; past it, a register counts as written only if it is whichever way
    //   the label is reached;
    // - an exit taken where a call ended the block follows a call, and an exit as recorded
    //   has a call before it;
    // - the block ends with an exit always taken, and only a label follows another.
    // - an instruction of the host's x87 stack finds on it the registers it takes, and
    //   leaves it no more than the stack has; the stack is empty wherever the block may be
    //   left or reached from elsewhere, and where code that is not the block's runs: at a
    //   marker, a call, an exit and a label, and at an instruction that names a label or
    //   a landing.
    // Until a block is placed it has no spill slot; once placed, no virtual register is an
    // operand, and a spill slot is one only of a copy, of a call, and of a host instruction
    // where that takes an x87 value, which the slot holds, or memory, which the slot's
    // cell is. Once stacked, no host instruction takes an x87 value.
    std::expected<void, Violation> verify(const Block& block, const Host& host, BlockStage stage = BlockStage::Covered);
}
