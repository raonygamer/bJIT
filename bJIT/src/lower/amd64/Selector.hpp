#pragma once

#include "bil/Block.hpp"
#include "lower/amd64/InstructionLowering.hpp"

#include <optional>

// bIL into amd64 code by patterns: host instructions chosen for the operations lifted from one
// guest instruction, the guest's registers where translated code keeps them, and the flags
// in RFLAGS. A pattern takes a tree of operations into one host instruction, with what it reads
// folded into its operands: a getstate is its register, a constant an immediate, a load
// a memory operand, address arithmetic an address. The flags the lifter computes from a
// result, which bil::matchFlag recognizes, are what the host instruction computing that
// result sets, and need no code of their own.
//
// Selection plans every host instruction before it emits any, and gives up, having
// emitted nothing, where no pattern takes an operation; lowerInstruction then lowers it operation by
// operation.
namespace bjit::lower::amd64
{
    std::optional<Outcome> selectInstruction(Translation& translation, const bil::Block& block, Address next, bool continues);
}
