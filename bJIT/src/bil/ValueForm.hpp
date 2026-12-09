#pragma once

#include "bil/Block.hpp"

#include <cstdint>

// What a value is in terms of others, as the operations that compute it show: for passes and
// lowerings that recognize a value however the passes before them rewrote its operations.
namespace bjit::bil
{
    // A value as another plus a constant: Base Absolute where it is the constant alone.
    struct Offset
    {
        static constexpr std::uint32_t Absolute = 0xFFFFFFFF;

        std::uint32_t Base = Absolute;
        std::uint32_t Constant = 0;
    };

    // An i32 value through the adds and subtracts of constants that compute it.
    Offset offsetOf(const Block& block, std::uint32_t value);

    // An index into length slots, a power of two, which getstateat and setstateat take
    // modulo length: through the adds and subtracts of constants that compute it, and the
    // masks that keep its low bits, its Constant modulo length.
    Offset indexOf(const Block& block, std::uint32_t value, std::uint32_t length);

    // The value whose bits are value's low width bits, where an operation already computes them:
    // value itself where it is that wide, the value an extension or truncation took them
    // from, or the part an insert put there. 0xFFFFFFFF where none does.
    std::uint32_t lowBits(const Block& block, std::uint32_t value, std::uint32_t width);
}
