#pragma once

#include <cstdint>

// f80 values the x87 lifting uses, as their significand and their sign and exponent: those
// FLD's constants push, rounded to nearest as the x87 rounds them, and the bounds its
// classifications compare against.
namespace bjit::lift
{
    struct X87Constant
    {
        std::uint64_t Significand = 0;
        std::uint16_t Top = 0;
    };

    namespace x87constants
    {
        inline constexpr std::uint64_t Integer = std::uint64_t{ 1 } << 63;

        inline constexpr X87Constant Zero{ 0, 0 };
        inline constexpr X87Constant One{ Integer, 0x3FFF };
        inline constexpr X87Constant Eight{ Integer, 0x4002 };
        inline constexpr X87Constant Pi{ 0xC90FDAA22168C235, 0x4000 };
        inline constexpr X87Constant Log2E{ 0xB8AA3B295C17F0BC, 0x3FFF };
        inline constexpr X87Constant Log2Ten{ 0xD49A784BCD1B8AFE, 0x4000 };
        inline constexpr X87Constant Log10Two{ 0x9A209A84FBCFF799, 0x3FFD };
        inline constexpr X87Constant Ln2{ 0xB17217F7D1CF79AC, 0x3FFE };
        inline constexpr X87Constant Infinity{ Integer, 0x7FFF };
        // The least normal f80: below it, and above zero, are the denormals.
        inline constexpr X87Constant LeastNormal{ Integer, 0x0001 };
    }
}
