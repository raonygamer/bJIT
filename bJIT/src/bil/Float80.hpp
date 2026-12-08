#pragma once

#include <cstdint>

// bIL's f80, the x87's 80-bit extended float, computed in software on 64-bit integers, so
// that every host gives the same bits: those an x87 gives with its precision control at 64
// bits. Results round as Rounding says. NaNs are the x87's: an operation on NaNs gives the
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

    struct Float80
    {
        // The significand, its integer bit explicit at bit 63.
        std::uint64_t Significand = 0;
        // The sign at bit 15 and the biased exponent below it.
        std::uint16_t Top = 0;

        bool operator==(const Float80&) const = default;

        // NaN, or an operand the x87 refuses.
        bool isUnordered() const noexcept;

        static Float80 add(Float80 left, Float80 right, Rounding rounding = Rounding::Nearest) noexcept;
        static Float80 subtract(Float80 left, Float80 right, Rounding rounding = Rounding::Nearest) noexcept;
        static Float80 multiply(Float80 left, Float80 right, Rounding rounding = Rounding::Nearest) noexcept;
        static Float80 divide(Float80 left, Float80 right, Rounding rounding = Rounding::Nearest) noexcept;
        static Float80 squareRoot(Float80 value, Rounding rounding = Rounding::Nearest) noexcept;
        // value times 2 to the power of scale truncated toward zero.
        static Float80 scale(Float80 value, Float80 scale) noexcept;
        // The remainder of left by right, exact: its quotient truncated toward zero, or
        // rounded to nearest with ties to even.
        static Float80 remainder(Float80 left, Float80 right, bool nearest) noexcept;
        // value rounded to an integer.
        static Float80 roundToIntegral(Float80 value, Rounding rounding) noexcept;
        // value's significand rounded to bits, to nearest with ties to even, its exponent's
        // range kept: the x87's precision control.
        static Float80 roundSignificand(Float80 value, unsigned bits) noexcept;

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
