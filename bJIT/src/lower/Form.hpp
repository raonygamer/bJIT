#pragma once

#include "bil/Block.hpp"
#include "bil/Interpreter.hpp"
#include "lower/Builder.hpp"
#include "lower/Host.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace bjit::lower
{
    // What Cover covers: the bIL block, and its operations as the interpreter prepares
    // them, one for each.
    struct CoverSource
    {
        const bil::Block& Code;
        const bil::PreparedBlock& Prepared;
        const Host& Target;
    };

    // Of CoverTarget::RegisterOf: a value that has no virtual register.
    constexpr std::uint32_t NoRegister = UINT32_MAX;

    // Where a form's expansion goes: the block being built, and the virtual register of
    // each of the bIL block's values that has one so far.
    struct CoverTarget
    {
        Builder& Out;
        std::vector<std::uint32_t>& RegisterOf;
    };

    // A way to lower a bIL operation: whether it takes the one at an index, which reads the
    // source and nothing else, what choosing it costs against the others that take it, and
    // the instructions it is.
    struct Form
    {
        std::string_view Name;
        std::uint32_t Cost = 0;
        bool (*Matches)(const CoverSource& source, std::uint32_t index) = nullptr;
        void (*Expand)(const CoverSource& source, std::uint32_t index, CoverTarget& target) = nullptr;
    };

    // The forms a host has, by the opcode of the operation each takes: Cover asks only an
    // operation's own of it. An empty table has every operation take the generic form.
    using FormTable = std::array<std::span<const Form>, bil::OpcodeCount>;

    // The form every operation has, whatever the host: its interpreter handler's call, on
    // the operation as prepared and the spill slots of its values, then an exit taken where
    // the handler ended the block. It costs more than any form a host has.
    extern const Form GenericForm;
}
