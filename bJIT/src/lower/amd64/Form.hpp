#pragma once

#include "lower/Form.hpp"

namespace bjit::lower::amd64
{
    // amd64's forms, by opcode: each expands to the instructions Instruction.hpp names, on
    // virtual registers that hold their values zero-extended. An operation none of them
    // takes has the generic form.
    //
    // So far: constants of the integer types and i1; getstate and setstate of slots of
    // the integer types; add, sub, and, or, xor, not and neg.
    const FormTable& forms() noexcept;
}
