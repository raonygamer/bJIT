#include "bil/Float80.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <utility>

namespace bjit::bil
{
    namespace
    {
        constexpr std::uint64_t IntegerBit = std::uint64_t{ 1 } << 63;
        constexpr std::uint64_t QuietBit = std::uint64_t{ 1 } << 62;
        constexpr std::uint64_t Half = IntegerBit;
        constexpr std::int32_t Bias = 16383;
        constexpr std::uint32_t MaxExponent = 0x7FFF;
        constexpr std::uint16_t SignBit = 0x8000;
        constexpr Float80 Indefinite{ IntegerBit | QuietBit, SignBit | MaxExponent };

        // An unsigned 128-bit integer.
        struct Wide
        {
            std::uint64_t High = 0;
            std::uint64_t Low = 0;
        };

        bool isZero(Wide value) noexcept
        {
            return value.High == 0 && value.Low == 0;
        }

        bool isBelow(Wide left, Wide right) noexcept
        {
            return left.High < right.High || (left.High == right.High && left.Low < right.Low);
        }

        Wide addWide(Wide left, Wide right, bool& carry) noexcept
        {
            const std::uint64_t low = left.Low + right.Low;
            const std::uint64_t lowCarry = low < left.Low ? 1 : 0;
            const std::uint64_t high = left.High + right.High;
            const std::uint64_t sum = high + lowCarry;
            carry = high < left.High || sum < high;
            return { sum, low };
        }

        Wide subtractWide(Wide left, Wide right) noexcept
        {
            const std::uint64_t borrow = left.Low < right.Low ? 1 : 0;
            return { left.High - right.High - borrow, left.Low - right.Low };
        }

        Wide shiftLeft(Wide value, std::uint32_t count) noexcept
        {
            if (count == 0)
            {
                return value;
            }
            if (count >= 128)
            {
                return {};
            }
            if (count >= 64)
            {
                return { value.Low << (count - 64), 0 };
            }
            return { (value.High << count) | (value.Low >> (64 - count)), value.Low << count };
        }

        // value shifted right by count, the bits shifted out ORed into bit 0, so that what
        // rounding needs of them stays.
        Wide shiftRightJamming(Wide value, std::uint32_t count) noexcept
        {
            if (count == 0)
            {
                return value;
            }
            if (count >= 128)
            {
                return { 0, isZero(value) ? 0u : 1u };
            }
            Wide shifted;
            std::uint64_t lost = 0;
            if (count >= 64)
            {
                lost = value.Low | (count > 64 ? value.High << (128 - count) : 0);
                shifted = { 0, count == 64 ? value.High : value.High >> (count - 64) };
            }
            else
            {
                lost = value.Low << (64 - count);
                shifted = { value.High >> count, (value.Low >> count) | (value.High << (64 - count)) };
            }
            shifted.Low |= lost != 0 ? 1 : 0;
            return shifted;
        }

        std::uint32_t leadingZeros(Wide value) noexcept
        {
            return value.High != 0 ? static_cast<std::uint32_t>(std::countl_zero(value.High)) : 64 + static_cast<std::uint32_t>(std::countl_zero(value.Low));
        }

        Wide multiplyWide(std::uint64_t left, std::uint64_t right) noexcept
        {
            const std::uint64_t leftLow = left & 0xFFFF'FFFF;
            const std::uint64_t leftHigh = left >> 32;
            const std::uint64_t rightLow = right & 0xFFFF'FFFF;
            const std::uint64_t rightHigh = right >> 32;
            const std::uint64_t lowLow = leftLow * rightLow;
            const std::uint64_t lowHigh = leftLow * rightHigh;
            const std::uint64_t highLow = leftHigh * rightLow;
            const std::uint64_t highHigh = leftHigh * rightHigh;
            const std::uint64_t middle = (lowLow >> 32) + (lowHigh & 0xFFFF'FFFF) + (highLow & 0xFFFF'FFFF);
            return { highHigh + (lowHigh >> 32) + (highLow >> 32) + (middle >> 32), (middle << 32) | (lowLow & 0xFFFF'FFFF) };
        }

        bool isNegative(Float80 value) noexcept
        {
            return (value.Top & SignBit) != 0;
        }

        std::uint32_t exponentOf(Float80 value) noexcept
        {
            return value.Top & MaxExponent;
        }

        Float80 make(bool negative, std::uint32_t exponent, std::uint64_t significand) noexcept
        {
            return { significand, static_cast<std::uint16_t>((negative ? SignBit : 0) | exponent) };
        }

        Float80 zero(bool negative) noexcept
        {
            return make(negative, 0, 0);
        }

        Float80 infinity(bool negative) noexcept
        {
            return make(negative, MaxExponent, IntegerBit);
        }

        bool isNaN(Float80 value) noexcept
        {
            return exponentOf(value) == MaxExponent && (value.Significand << 1) != 0;
        }

        bool isInfinity(Float80 value) noexcept
        {
            return exponentOf(value) == MaxExponent && value.Significand == IntegerBit;
        }

        bool isZero(Float80 value) noexcept
        {
            return exponentOf(value) == 0 && value.Significand == 0;
        }

        // Unnormals, and pseudo-NaNs and pseudo-infinities: an exponent but no integer bit.
        bool isRefused(Float80 value) noexcept
        {
            return exponentOf(value) != 0 && (value.Significand & IntegerBit) == 0;
        }

        // A finite value, not zero, as Significand × 2^(Exponent − 63), its significand's
        // top bit set.
        struct Unpacked
        {
            bool Negative = false;
            std::int32_t Exponent = 0;
            std::uint64_t Significand = 0;
        };

        Unpacked unpack(Float80 value) noexcept
        {
            Unpacked unpacked{ .Negative = isNegative(value), .Exponent = static_cast<std::int32_t>(exponentOf(value)) - Bias, .Significand = value.Significand };
            // A denormal's exponent is the least normal one's.
            if (exponentOf(value) == 0)
            {
                const auto shift = static_cast<std::int32_t>(std::countl_zero(value.Significand));
                unpacked.Exponent = 1 - Bias - shift;
                unpacked.Significand <<= shift;
            }
            return unpacked;
        }

        // Whether a value whose kept bits end in kept, with rest the bits dropped from it
        // aligned at bit 63, rounds away from zero.
        bool roundsUp(Rounding rounding, bool negative, std::uint64_t kept, std::uint64_t rest) noexcept
        {
            const bool exact = rest == 0;
            // By Rounding.
            const bool table[] = {
                rest > Half || (rest == Half && (kept & 1) != 0),
                negative && !exact,
                !negative && !exact,
                false,
            };
            return table[static_cast<std::size_t>(rounding)];
        }

        // Overflow: infinity, or the greatest finite value where rounding goes toward zero.
        bool overflowsToInfinity(Rounding rounding, bool negative) noexcept
        {
            return rounding == Rounding::Nearest || (rounding == Rounding::Up && !negative) || (rounding == Rounding::Down && negative);
        }

        // The value nearest significand × 2^(exponent − 127), significand's top bit set, as
        // control says: its significand field's low bits dropped where the precision is
        // reduced, a denormal's as a normal's, and below the least exponent denormal. A
        // value of a narrower format's range, denormal there, is normal as an f80.
        Float80 roundPack(bool negative, std::int32_t exponent, Wide significand, Control control) noexcept
        {
            // exponent is the integer bit's, at bit 127 of significand.
            if (exponent < control.LeastExponent)
            {
                significand = shiftRightJamming(significand, static_cast<std::uint32_t>(std::min<std::int64_t>(static_cast<std::int64_t>(control.LeastExponent) - exponent, 128)));
                exponent = control.LeastExponent;
            }
            const std::uint32_t dropped = 64u - control.Precision;
            // The kept bits at the bottom, and the rest from bit 63 down.
            std::uint64_t kept = significand.High;
            std::uint64_t rest = significand.Low;
            if (dropped != 0)
            {
                rest = (kept << control.Precision) | (significand.Low != 0 ? 1 : 0);
                kept >>= dropped;
            }
            const bool up = roundsUp(control.Mode, negative, kept, rest);
            std::uint64_t field = 0;
            if (dropped == 0)
            {
                field = kept + (up ? 1 : 0);
                if (up && field == 0)
                {
                    field = IntegerBit;
                    exponent++;
                }
            }
            else
            {
                kept += up ? 1 : 0;
                if ((kept >> control.Precision) != 0)
                {
                    kept >>= 1;
                    exponent++;
                }
                field = kept << dropped;
            }
            if (exponent > control.GreatestExponent)
            {
                return overflowsToInfinity(control.Mode, negative) ? infinity(negative) : make(negative, static_cast<std::uint32_t>(control.GreatestExponent + Bias), ~std::uint64_t{ 0 } << dropped);
            }
            if (field == 0)
            {
                return zero(negative);
            }
            if ((field & IntegerBit) == 0 && exponent + Bias > 1)
            {
                const auto zeros = static_cast<std::int32_t>(std::countl_zero(field));
                field <<= zeros;
                exponent -= zeros;
            }
            const std::int32_t biased = (field & IntegerBit) != 0 ? exponent + Bias : 0;
            return make(negative, static_cast<std::uint32_t>(biased), field);
        }

        // value × 2^(exponent − 127), any bits set, normalized and rounded.
        Float80 normalizeRound(bool negative, std::int32_t exponent, Wide value, Control control) noexcept
        {
            const std::uint32_t zeros = leadingZeros(value);
            return roundPack(negative, exponent - static_cast<std::int32_t>(zeros), shiftLeft(value, zeros), control);
        }

        Float80 quiet(Float80 value) noexcept
        {
            value.Significand |= QuietBit;
            return value;
        }

        // Of two operands, one or both NaN: the quiet form of the NaN, or of the one with
        // the larger significand, the quiet one where only one is, and the positive one
        // where they are equal.
        Float80 propagate(Float80 left, Float80 right) noexcept
        {
            if (!isNaN(left))
            {
                return quiet(right);
            }
            if (!isNaN(right))
            {
                return quiet(left);
            }
            const bool leftQuiet = (left.Significand & QuietBit) != 0;
            const bool rightQuiet = (right.Significand & QuietBit) != 0;
            if (leftQuiet != rightQuiet)
            {
                return quiet(leftQuiet ? left : right);
            }
            if (left.Significand != right.Significand)
            {
                return quiet(left.Significand > right.Significand ? left : right);
            }
            return quiet(left.Top < right.Top ? left : right);
        }

        // What an operation on these operands gives without computing: where one is
        // refused, or NaN.
        bool special(Float80 left, Float80 right, Float80& result) noexcept
        {
            if (isRefused(left) || isRefused(right))
            {
                result = Indefinite;
                return true;
            }
            if (isNaN(left) || isNaN(right))
            {
                result = propagate(left, right);
                return true;
            }
            return false;
        }

        Float80 sum(Float80 left, Float80 right, bool negateRight, Control control) noexcept
        {
            Float80 result;
            if (special(left, right, result))
            {
                return result;
            }
            const bool leftNegative = isNegative(left);
            const bool rightNegative = isNegative(right) != negateRight;
            if (isInfinity(left))
            {
                return isInfinity(right) && leftNegative != rightNegative ? Indefinite : infinity(leftNegative);
            }
            if (isInfinity(right))
            {
                return infinity(rightNegative);
            }
            if (isZero(left) && isZero(right))
            {
                return zero(leftNegative == rightNegative ? leftNegative : control.Mode == Rounding::Down);
            }
            if (isZero(right))
            {
                const Unpacked kept = unpack(left);
                return roundPack(leftNegative, kept.Exponent, { kept.Significand, 0 }, control);
            }
            if (isZero(left))
            {
                const Unpacked kept = unpack(right);
                return roundPack(rightNegative, kept.Exponent, { kept.Significand, 0 }, control);
            }
            Unpacked big = unpack(left);
            Unpacked small = unpack(right);
            big.Negative = leftNegative;
            small.Negative = rightNegative;
            if (big.Exponent < small.Exponent || (big.Exponent == small.Exponent && big.Significand < small.Significand))
            {
                std::swap(big, small);
            }
            const Wide larger{ big.Significand, 0 };
            const auto distance = static_cast<std::uint32_t>(std::min<std::int64_t>(static_cast<std::int64_t>(big.Exponent) - small.Exponent, 128));
            const Wide smaller = shiftRightJamming({ small.Significand, 0 }, distance);
            if (big.Negative == small.Negative)
            {
                bool carry = false;
                Wide total = addWide(larger, smaller, carry);
                if (carry)
                {
                    total = shiftRightJamming(total, 1);
                    total.High |= IntegerBit;
                    return roundPack(big.Negative, big.Exponent + 1, total, control);
                }
                return roundPack(big.Negative, big.Exponent, total, control);
            }
            const Wide difference = subtractWide(larger, smaller);
            if (isZero(difference))
            {
                return zero(control.Mode == Rounding::Down);
            }
            return normalizeRound(big.Negative, big.Exponent, difference, control);
        }

        // value's magnitude truncated to an integer, saturated at limit.
        std::uint64_t truncatedMagnitude(const Unpacked& value, std::uint64_t limit) noexcept
        {
            if (value.Exponent < 0)
            {
                return 0;
            }
            if (value.Exponent >= 63)
            {
                return value.Exponent == 63 ? std::min(value.Significand, limit) : limit;
            }
            return std::min(value.Significand >> (63 - value.Exponent), limit);
        }

        // An IEEE binary format's bits from an f80: FractionBits below the exponent's
        // ExponentBits.
        template <std::uint32_t FractionBits, std::uint32_t ExponentBits>
        std::uint64_t toBinary(Float80 value, Rounding rounding) noexcept
        {
            constexpr std::int32_t FormatBias = (1 << (ExponentBits - 1)) - 1;
            constexpr std::uint64_t FormatMaxExponent = (std::uint64_t{ 1 } << ExponentBits) - 1;
            constexpr std::uint64_t FractionMask = (std::uint64_t{ 1 } << FractionBits) - 1;
            constexpr std::uint32_t Dropped = 63 - FractionBits;
            if (isRefused(value))
            {
                value = Indefinite;
            }
            const bool negative = isNegative(value);
            const std::uint64_t sign = negative ? std::uint64_t{ 1 } << (FractionBits + ExponentBits) : 0;
            if (isNaN(value))
            {
                // Quiet, its payload's top bits kept.
                const std::uint64_t fraction = ((value.Significand << 1) >> (64 - FractionBits)) | (std::uint64_t{ 1 } << (FractionBits - 1));
                return sign | (FormatMaxExponent << FractionBits) | fraction;
            }
            if (isInfinity(value))
            {
                return sign | (FormatMaxExponent << FractionBits);
            }
            if (isZero(value))
            {
                return sign;
            }
            const Unpacked unpacked = unpack(value);
            std::int64_t biased = static_cast<std::int64_t>(unpacked.Exponent) + FormatBias;
            if (biased >= static_cast<std::int64_t>(FormatMaxExponent))
            {
                return sign | (overflowsToInfinity(rounding, negative) ? FormatMaxExponent << FractionBits : ((FormatMaxExponent - 1) << FractionBits) | FractionMask);
            }
            // The kept bits at the bottom of High, the rest from bit 63 of Low down.
            std::uint32_t shift = Dropped;
            if (biased < 1)
            {
                shift = static_cast<std::uint32_t>(std::min<std::int64_t>(Dropped + 1 - biased, 128));
                biased = 0;
            }
            const Wide shifted = shiftRightJamming({ unpacked.Significand, 0 }, shift);
            std::uint64_t kept = shifted.High;
            if (roundsUp(rounding, negative, kept, shifted.Low))
            {
                kept++;
            }
            // A carry out of the significand, or out of a denormal into the least normal
            // exponent, goes on into the exponent's field.
            const std::uint64_t bits = biased == 0 ? kept : (static_cast<std::uint64_t>(biased - 1) << FractionBits) + kept;
            if ((bits >> FractionBits) >= FormatMaxExponent)
            {
                return sign | (overflowsToInfinity(rounding, negative) ? FormatMaxExponent << FractionBits : ((FormatMaxExponent - 1) << FractionBits) | FractionMask);
            }
            return sign | bits;
        }

        template <std::uint32_t FractionBits, std::uint32_t ExponentBits>
        Float80 fromBinary(std::uint64_t bits) noexcept
        {
            constexpr std::int32_t FormatBias = (1 << (ExponentBits - 1)) - 1;
            constexpr std::uint64_t FormatMaxExponent = (std::uint64_t{ 1 } << ExponentBits) - 1;
            constexpr std::uint64_t FractionMask = (std::uint64_t{ 1 } << FractionBits) - 1;
            const bool negative = ((bits >> (FractionBits + ExponentBits)) & 1) != 0;
            const std::uint64_t exponent = (bits >> FractionBits) & FormatMaxExponent;
            const std::uint64_t fraction = bits & FractionMask;
            if (exponent == FormatMaxExponent)
            {
                // A signaling NaN is quieted, as loading it does with the exception masked.
                return fraction == 0 ? infinity(negative) : make(negative, MaxExponent, IntegerBit | QuietBit | (fraction << (63 - FractionBits)));
            }
            if (exponent == 0)
            {
                if (fraction == 0)
                {
                    return zero(negative);
                }
                const auto zeros = static_cast<std::int32_t>(std::countl_zero(fraction));
                // fraction × 2^(1 − FormatBias − FractionBits), its top bit moved to bit 63.
                return make(negative, static_cast<std::uint32_t>(64 - FormatBias - static_cast<std::int32_t>(FractionBits) - zeros + Bias), fraction << zeros);
            }
            return make(negative, static_cast<std::uint32_t>(static_cast<std::int32_t>(exponent) - FormatBias + Bias), IntegerBit | (fraction << (63 - FractionBits)));
        }
    }

    Control Control::fromWord(std::uint16_t word) noexcept
    {
        // By PC: 00 24 bits, 01 reserved, 10 53, 11 64.
        constexpr std::uint8_t PrecisionTable[] = { 24, 24, 53, 64 };
        return { .Mode = static_cast<Rounding>((word >> 10) & 3), .Precision = PrecisionTable[(word >> 8) & 3] };
    }

    bool Float80::isUnordered() const noexcept
    {
        return isNaN(*this) || isRefused(*this);
    }

    Float80 Float80::add(Float80 left, Float80 right, Control control) noexcept
    {
        return sum(left, right, false, control);
    }

    Float80 Float80::subtract(Float80 left, Float80 right, Control control) noexcept
    {
        return sum(left, right, true, control);
    }

    Float80 Float80::multiply(Float80 left, Float80 right, Control control) noexcept
    {
        Float80 result;
        if (special(left, right, result))
        {
            return result;
        }
        const bool negative = isNegative(left) != isNegative(right);
        if (isInfinity(left) || isInfinity(right))
        {
            return isZero(left) || isZero(right) ? Indefinite : infinity(negative);
        }
        if (isZero(left) || isZero(right))
        {
            return zero(negative);
        }
        const Unpacked x = unpack(left);
        const Unpacked y = unpack(right);
        // x × y is their product × 2^(x's + y's exponents − 126).
        return normalizeRound(negative, x.Exponent + y.Exponent + 1, multiplyWide(x.Significand, y.Significand), control);
    }

    Float80 Float80::divide(Float80 left, Float80 right, Control control) noexcept
    {
        Float80 result;
        if (special(left, right, result))
        {
            return result;
        }
        const bool negative = isNegative(left) != isNegative(right);
        if (isInfinity(left))
        {
            return isInfinity(right) ? Indefinite : infinity(negative);
        }
        if (isInfinity(right))
        {
            return zero(negative);
        }
        if (isZero(right))
        {
            return isZero(left) ? Indefinite : infinity(negative);
        }
        if (isZero(left))
        {
            return zero(negative);
        }
        const Unpacked x = unpack(left);
        const Unpacked y = unpack(right);
        // The quotient's 66 bits, floor(x × 2^65 / y), one at a time, and whether a
        // remainder is left.
        Wide quotient;
        std::uint64_t remainder = x.Significand;
        for (std::uint32_t i = 0; i < 66; i++)
        {
            bool over = false;
            if (i != 0)
            {
                over = (remainder >> 63) != 0;
                remainder <<= 1;
            }
            const bool bit = over || remainder >= y.Significand;
            if (bit)
            {
                remainder -= y.Significand;
            }
            quotient = shiftLeft(quotient, 1);
            quotient.Low |= bit ? 1 : 0;
        }
        const std::uint32_t zeros = leadingZeros(quotient);
        Wide significand = shiftLeft(quotient, zeros);
        significand.Low |= remainder != 0 ? 1 : 0;
        // x / y is the quotient × 2^(x's − y's exponents − 65).
        return roundPack(negative, x.Exponent - y.Exponent + 62 - static_cast<std::int32_t>(zeros), significand, control);
    }

    Float80 Float80::squareRoot(Float80 value, Control control) noexcept
    {
        if (isRefused(value))
        {
            return Indefinite;
        }
        if (isNaN(value))
        {
            return quiet(value);
        }
        if (isZero(value))
        {
            return value;
        }
        if (isNegative(value))
        {
            return Indefinite;
        }
        if (isInfinity(value))
        {
            return value;
        }
        const Unpacked x = unpack(value);
        // value is radicand × 2^(power), power even, the radicand of 127 or 128 bits.
        const std::int32_t scaled = x.Exponent - 63;
        const bool even = (scaled & 1) == 0;
        const Wide radicand = even ? Wide{ x.Significand, 0 } : Wide{ x.Significand >> 1, x.Significand << 63 };
        const std::int32_t power = scaled - (even ? 64 : 63);
        // Its root's 64 bits, two of the radicand's at a time.
        Wide remainder;
        std::uint64_t root = 0;
        for (std::uint32_t i = 0; i < 64; i++)
        {
            const std::uint32_t at = 126 - 2 * i;
            const std::uint64_t pair = at >= 64 ? (radicand.High >> (at - 64)) & 3 : (radicand.Low >> at) & 3;
            remainder = shiftLeft(remainder, 2);
            remainder.Low |= pair;
            const Wide trial = shiftLeft({ 0, root }, 2);
            const Wide candidate{ trial.High, trial.Low | 1 };
            root <<= 1;
            if (!isBelow(remainder, candidate))
            {
                remainder = subtractWide(remainder, candidate);
                root |= 1;
            }
        }
        // The root is never halfway: above it by more than half where the remainder is
        // greater than the root.
        std::uint64_t rest = 0;
        if (!isZero(remainder))
        {
            rest = isBelow({ 0, root }, remainder) ? Half | 1 : 1;
        }
        return roundPack(false, power / 2 + 63, { root, rest }, control);
    }

    Float80 Float80::round(Float80 value, Control control) noexcept
    {
        if (isRefused(value))
        {
            return Indefinite;
        }
        if (isNaN(value))
        {
            return quiet(value);
        }
        if (isZero(value) || isInfinity(value))
        {
            return value;
        }
        const Unpacked x = unpack(value);
        return roundPack(x.Negative, x.Exponent, { x.Significand, 0 }, control);
    }

    Float80 Float80::scale(Float80 value, Float80 scale) noexcept
    {
        Float80 result;
        if (special(value, scale, result))
        {
            return result;
        }
        if (isInfinity(scale))
        {
            if (isNegative(scale))
            {
                return isInfinity(value) ? Indefinite : zero(isNegative(value));
            }
            return isZero(value) ? Indefinite : infinity(isNegative(value));
        }
        if (isZero(value) || isInfinity(value))
        {
            return value;
        }
        // Past these, every finite value is already zero or infinite.
        constexpr std::uint64_t Limit = 100'000;
        std::int64_t power = 0;
        if (!isZero(scale))
        {
            const Unpacked by = unpack(scale);
            const auto magnitude = static_cast<std::int64_t>(truncatedMagnitude(by, Limit));
            power = by.Negative ? -magnitude : magnitude;
        }
        const Unpacked x = unpack(value);
        return roundPack(x.Negative, static_cast<std::int32_t>(x.Exponent + power), { x.Significand, 0 }, Control{});
    }

    Float80 Float80::remainder(Float80 left, Float80 right, bool nearest) noexcept
    {
        Float80 result;
        if (special(left, right, result))
        {
            return result;
        }
        if (isInfinity(left) || isZero(right))
        {
            return Indefinite;
        }
        if (isZero(left))
        {
            return left;
        }
        const Unpacked x = unpack(left);
        if (isInfinity(right))
        {
            return roundPack(x.Negative, x.Exponent, { x.Significand, 0 }, Control{});
        }
        const Unpacked y = unpack(right);
        bool negative = x.Negative;
        // The remainder, at y's scale: x's significand × 2^(distance) mod y's, and the
        // quotient's last bit.
        std::uint64_t remainder = x.Significand;
        std::int32_t exponent = y.Exponent;
        bool odd = false;
        const std::int32_t distance = x.Exponent - y.Exponent;
        if (distance < 0)
        {
            exponent = x.Exponent;
        }
        else
        {
            for (std::int32_t i = 0; i <= distance; i++)
            {
                bool over = false;
                if (i != 0)
                {
                    over = (remainder >> 63) != 0;
                    remainder <<= 1;
                }
                odd = over || remainder >= y.Significand;
                if (odd)
                {
                    remainder -= y.Significand;
                }
            }
        }
        if (nearest && distance >= -1)
        {
            // Twice the remainder against the divisor, both at the divisor's scale: past
            // half, or at half with an odd quotient, it goes to the other side.
            const Wide twice = distance == -1 ? Wide{ 0, remainder } : shiftLeft({ 0, remainder }, 1);
            const Wide divisor{ 0, y.Significand };
            if (isBelow(divisor, twice) || (!isBelow(twice, divisor) && odd))
            {
                const Wide scaledDivisor = distance == -1 ? shiftLeft(divisor, 1) : divisor;
                const Wide difference = subtractWide(scaledDivisor, { 0, remainder });
                negative = !negative;
                return normalizeRound(negative, exponent + 64, difference, Control{});
            }
        }
        if (remainder == 0)
        {
            return zero(x.Negative);
        }
        return normalizeRound(negative, exponent + 64, { 0, remainder }, Control{});
    }

    Float80 Float80::roundToIntegral(Float80 value, Rounding rounding) noexcept
    {
        if (isRefused(value))
        {
            return Indefinite;
        }
        if (isNaN(value))
        {
            return quiet(value);
        }
        if (isZero(value) || isInfinity(value))
        {
            return value;
        }
        const Unpacked x = unpack(value);
        if (x.Exponent >= 63)
        {
            return roundPack(x.Negative, x.Exponent, { x.Significand, 0 }, Control{});
        }
        // The integer part, and the fraction aligned at bit 63.
        std::uint64_t whole = 0;
        std::uint64_t fraction = 0;
        if (x.Exponent < 0)
        {
            fraction = x.Exponent == -1 ? x.Significand : (x.Exponent >= -64 ? (x.Significand >> (-1 - x.Exponent)) | 1 : 1);
        }
        else
        {
            const auto shift = static_cast<std::uint32_t>(63 - x.Exponent);
            whole = x.Significand >> shift;
            fraction = x.Significand << (64 - shift);
        }
        if (roundsUp(rounding, x.Negative, whole, fraction))
        {
            whole++;
        }
        if (whole == 0)
        {
            return zero(x.Negative);
        }
        return normalizeRound(x.Negative, 127, { 0, whole }, Control{});
    }

    namespace
    {
        // -1, 0 or 1 as left is less than, equal to or greater than right, both ordered.
        int compare(Float80 left, Float80 right) noexcept
        {
            if (isZero(left) && isZero(right))
            {
                return 0;
            }
            const bool leftNegative = isNegative(left);
            const bool rightNegative = isNegative(right);
            if (leftNegative != rightNegative)
            {
                return leftNegative ? -1 : 1;
            }
            const auto magnitude = [](Float80 value)
            {
                if (isZero(value))
                {
                    return std::pair<std::int32_t, std::uint64_t>{ -100'000, 0 };
                }
                if (isInfinity(value))
                {
                    return std::pair<std::int32_t, std::uint64_t>{ 100'000, 0 };
                }
                const Unpacked unpacked = unpack(value);
                return std::pair{ unpacked.Exponent, unpacked.Significand };
            };
            const auto leftMagnitude = magnitude(left);
            const auto rightMagnitude = magnitude(right);
            if (leftMagnitude == rightMagnitude)
            {
                return 0;
            }
            const bool smaller = leftMagnitude < rightMagnitude;
            return smaller != leftNegative ? -1 : 1;
        }
    }

    bool Float80::equal(Float80 left, Float80 right) noexcept
    {
        return !left.isUnordered() && !right.isUnordered() && compare(left, right) == 0;
    }

    bool Float80::less(Float80 left, Float80 right) noexcept
    {
        return !left.isUnordered() && !right.isUnordered() && compare(left, right) < 0;
    }

    bool Float80::lessEqual(Float80 left, Float80 right) noexcept
    {
        return !left.isUnordered() && !right.isUnordered() && compare(left, right) <= 0;
    }

    Float80 Float80::fromInteger(std::int64_t value) noexcept
    {
        if (value == 0)
        {
            return zero(false);
        }
        const bool negative = value < 0;
        const std::uint64_t magnitude = negative ? 0 - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
        const auto zeros = static_cast<std::uint32_t>(std::countl_zero(magnitude));
        return make(negative, static_cast<std::uint32_t>(63 - zeros + Bias), magnitude << zeros);
    }

    std::uint64_t Float80::toInteger(Float80 value, unsigned width) noexcept
    {
        const std::uint64_t mask = width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
        const std::uint64_t mostNegative = std::uint64_t{ 1 } << (width - 1);
        if (value.isUnordered() || isInfinity(value))
        {
            return mostNegative;
        }
        if (isZero(value))
        {
            return 0;
        }
        const Unpacked x = unpack(value);
        const std::uint64_t magnitude = truncatedMagnitude(x, ~std::uint64_t{ 0 });
        if (x.Exponent > 63 || magnitude > mostNegative || (!x.Negative && magnitude == mostNegative))
        {
            return mostNegative;
        }
        return (x.Negative ? 0 - magnitude : magnitude) & mask;
    }

    Float80 Float80::fromFloat32(std::uint32_t bits) noexcept
    {
        return fromBinary<23, 8>(bits);
    }

    Float80 Float80::fromFloat64(std::uint64_t bits) noexcept
    {
        return fromBinary<52, 11>(bits);
    }

    std::uint32_t Float80::toFloat32(Float80 value, Rounding rounding) noexcept
    {
        return static_cast<std::uint32_t>(toBinary<23, 8>(value, rounding));
    }

    std::uint64_t Float80::toFloat64(Float80 value, Rounding rounding) noexcept
    {
        return toBinary<52, 11>(value, rounding);
    }
}
