#pragma once

#include <cstdint>

// bIL's f80, the x87's 80-bit extended float, computed in software on 64-bit integers, so
// that every host gives the same bits an x87 gives. Results round once, as Control says. NaNs are the x87's: an operation on NaNs gives the
// quiet form of the one whose significand is larger, and an invalid operation the
// negative quiet NaN whose significand is only its integer and quiet bits, the indefinite.
// Unnormals, pseudo-NaNs and pseudo-infinities, which the i387 and later refuse, are
// invalid operands. Exceptions are masked: there are no traps and no status flags.
namespace bjit::bil
{
    // As the x87's rounding control numbers them.
    enum class Rounding : std::uint8_t
    {
        Nearest,
        Down,
        Up,
        TowardZero
    };

    // How an arithmetic result rounds: to Precision significant bits, as Mode says, in the
    // exponents' range from LeastExponent, the least normal one's, to GreatestExponent;
    // f80's by default. The x87's control word keeps f80's range at any precision; an IEEE
    // single's or double's is narrower.
    struct Control
    {
        Rounding Mode = Rounding::Nearest;
        // 24, 53 or 64.
        std::uint8_t Precision = 64;
        std::int32_t LeastExponent = -16382;
        std::int32_t GreatestExponent = 16383;

        // From a control word's PC and RC; PC's reserved 01 as 00.
        static Control fromWord(std::uint16_t word) noexcept;

        static constexpr Control binary32(Rounding mode) noexcept
        {
            return { .Mode = mode, .Precision = 24, .LeastExponent = -126, .GreatestExponent = 127 };
        }

        static constexpr Control binary64(Rounding mode) noexcept
        {
            return { .Mode = mode, .Precision = 53, .LeastExponent = -1022, .GreatestExponent = 1023 };
        }
    };

    struct Float80
    {
        // The significand, its integer bit explicit at bit 63.
        std::uint64_t Significand = 0;
        // The sign at bit 15 and the biased exponent below it.
        std::uint16_t Top = 0;

        bool operator==(const Float80&) const = default;

        // NaN, or an operand the x87 refuses.
        bool isUnordered() const noexcept;

        static Float80 add(Float80 left, Float80 right, Control control = {}) noexcept;
        static Float80 subtract(Float80 left, Float80 right, Control control = {}) noexcept;
        static Float80 multiply(Float80 left, Float80 right, Control control = {}) noexcept;
        static Float80 divide(Float80 left, Float80 right, Control control = {}) noexcept;
        static Float80 squareRoot(Float80 value, Control control = {}) noexcept;
        // value rounded as control says.
        static Float80 round(Float80 value, Control control) noexcept;
        // value times 2 to the power of scale truncated toward zero.
        static Float80 scale(Float80 value, Float80 scale) noexcept;
        // The remainder of left by right, exact: its quotient truncated toward zero, or
        // rounded to nearest with ties to even.
        static Float80 remainder(Float80 left, Float80 right, bool nearest) noexcept;
        // value rounded to an integer.
        static Float80 roundToIntegral(Float80 value, Rounding rounding) noexcept;

        static bool equal(Float80 left, Float80 right) noexcept;
        static bool less(Float80 left, Float80 right) noexcept;
        static bool lessEqual(Float80 left, Float80 right) noexcept;

        static Float80 fromInteger(std::int64_t value) noexcept;
        // value truncated toward zero to a signed integer of width bits; NaN and values out
        // of its range give its most negative.
        static std::uint64_t toInteger(Float80 value, unsigned width) noexcept;
        // From and to IEEE singles and doubles, by their bits.
        static Float80 fromFloat32(std::uint32_t bits) noexcept;
        static Float80 fromFloat64(std::uint64_t bits) noexcept;
        static std::uint32_t toFloat32(Float80 value, Rounding rounding = Rounding::Nearest) noexcept;
        static std::uint64_t toFloat64(Float80 value, Rounding rounding = Rounding::Nearest) noexcept;
    };
}
