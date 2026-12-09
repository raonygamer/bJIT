#pragma once

#include "bil/Block.hpp"

#include <cstdint>

// How a lifter writes a flag: as a function of the result of the operation that sets it,
// in a few fixed shapes. A lowering that computes that result with a host instruction
// setting the same flag finds here which flag value is which, so that it writes none of
// them itself.
namespace bjit::bil
{
    enum class FlagIdiom : std::uint8_t
    {
        // None of the shapes below.
        Other,
        // An i1 constant, Index.
        Constant,
        // eq(Root, 0).
        Zero,
        // ne(Root, 0).
        NonZero,
        // extract(Root, Index, 1).
        Bit,
        // not(trunc(popcount(trunc(Root, 8)), 1)), or without the inner trunc where Root is
        // an i8: whether Root's low byte has an even number of ones.
        Parity,
        // extract(xor(xor(Left, Right), Root), 4, 1): the carry out of bit 3 of an add or
        // subtract of Left and Right whose result is Root.
        Adjust,
        // addcarry or subborrow (Left, Right, Carry), whose operation is Root and Code.
        Carry,
        // addoverflow or suboverflow (Left, Right, Carry), whose operation is Root and Code.
        Overflow,
        // ne(sext(Root), Wide): whether Root, a product's low half, is not all of Wide.
        Truncated,
        // xor(Left, Right) of two i1s.
        Difference
    };

    struct FlagMatch
    {
        FlagIdiom Idiom = FlagIdiom::Other;
        std::uint32_t Root = 0;
        std::uint32_t Left = 0;
        std::uint32_t Right = 0;
        std::uint32_t Carry = 0;
        std::uint32_t Wide = 0;
        std::uint64_t Index = 0;
        Opcode Code = Opcode::Const;
    };

    // The shape of the i1 value at index value of block.
    FlagMatch matchFlag(const Block& block, std::uint32_t value);

    // Whether the value at index value is a constant, and which.
    bool isConstant(const Block& block, std::uint32_t value, std::uint64_t constant);
}
