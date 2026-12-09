#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace bjit::lower
{
    struct CoverSource;
    struct Form;

    // What the users of each of a bIL block's values need of it, by the forms that take
    // the block's operations.
    struct Demand
    {
        // For each operation: whether its value is an i1 its form leaves in the host's
        // flags, which a form that reads conditions reads there.
        std::vector<bool> Conditional;
        // For each operation: whether its value is needed in a register. One that is not
        // is conditional, and read only by forms that read it from the flags.
        std::vector<bool> Registered;
    };

    // The demand of source's operations, each taken by its form in chosen. A value is
    // conditional where its form leaves a condition, or hands on that of an operand that
    // is; it is registered where a form reads it and not as a condition. Plain, every
    // value is registered: what a form leaves in the flags it makes a value of too.
    Demand demand(const CoverSource& source, std::span<const Form* const> chosen, bool plain);
}
