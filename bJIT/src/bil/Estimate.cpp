#include "bil/Estimate.hpp"

#include <array>
#include <cstdint>

namespace bjit::bil
{
    namespace
    {
        constexpr std::uint32_t SignBit = 0x80000000;
        constexpr std::uint32_t ExponentMask = 0x7F800000;
        constexpr std::uint32_t FractionMask = 0x007FFFFF;
        constexpr std::uint32_t QuietBit = 0x00400000;
        constexpr std::uint32_t DefaultNaN = 0xFFC00000;
        constexpr std::uint32_t Infinity = 0x7F800000;
        // The estimates' fraction bits: 12 below the point.
        constexpr std::uint32_t EstimateBits = 12;
        constexpr std::uint32_t One = 1u << EstimateBits;

        // 2 / m at 12 bits' fraction, rounded to nearest, of m the middle of interval i of
        // [1, 2) cut in 2048: m = 1 + (2i + 1) / 4096, so 2 / m = 2^25 / (4096 + 2i + 1)
        // in units of 2^-12. Its fraction only: 2 / m lies in (1, 2).
        constexpr std::array<std::uint16_t, 2048> ReciprocalTable = []
        {
            std::array<std::uint16_t, 2048> table{};
            for (std::uint32_t i = 0; i < table.size(); i++)
            {
                const std::uint64_t divisor = 4096 + 2 * i + 1;
                const std::uint64_t rounded = ((std::uint64_t{ 1 } << 26) + divisor) / (2 * divisor);
                table[i] = static_cast<std::uint16_t>(rounded - One);
            }
            return table;
        }();

        // 2 / sqrt(x) at 12 bits' fraction, rounded to nearest, of x the middle of
        // interval i of [scale, 2 * scale) cut in 1024: x = scale * (2048 + 2i + 1) / 2048.
        // n rounds 2 / sqrt(x) * 2^12 = sqrt(2^37 / (scale * b)), b = 2048 + 2i + 1, where
        // (2n - 1)^2 * scale * b <= 2^39 < (2n + 1)^2 * scale * b. Its fraction only.
        constexpr std::array<std::uint16_t, 1024> reciprocalSqrtTable(std::uint64_t scale)
        {
            std::array<std::uint16_t, 1024> table{};
            for (std::uint32_t i = 0; i < table.size(); i++)
            {
                const std::uint64_t divisor = scale * (2048 + 2 * i + 1);
                // The least n in [2^12, 2^13] with (2n + 1)^2 * divisor > 2^39.
                std::uint64_t low = One;
                std::uint64_t high = 2 * One;
                while (low < high)
                {
                    const std::uint64_t n = (low + high) / 2;
                    if ((2 * n + 1) * (2 * n + 1) * divisor > (std::uint64_t{ 1 } << 39))
                    {
                        high = n;
                    }
                    else
                    {
                        low = n + 1;
                    }
                }
                table[i] = static_cast<std::uint16_t>(low - One);
            }
            return table;
        }

        // Of an odd unbiased exponent, x in [2, 4); of an even one, in [1, 2).
        constexpr std::array<std::uint16_t, 1024> OddSqrtTable = reciprocalSqrtTable(2);
        constexpr std::array<std::uint16_t, 1024> EvenSqrtTable = reciprocalSqrtTable(1);

        static_assert(ReciprocalTable.front() == 0xFFE && ReciprocalTable.back() == 1);
        static_assert(EvenSqrtTable.front() == 0xFFE && OddSqrtTable.front() == 0x69F);

        bool isNaN(std::uint32_t bits) noexcept
        {
            return (bits & ExponentMask) == ExponentMask && (bits & FractionMask) != 0;
        }
    }

    std::uint32_t reciprocalEstimate(std::uint32_t bits) noexcept
    {
        const std::uint32_t sign = bits & SignBit;
        const std::uint32_t exponent = (bits & ExponentMask) >> 23;
        if (isNaN(bits))
        {
            return bits | QuietBit;
        }
        if (exponent == 0)
        {
            return sign | Infinity;
        }
        if (exponent == 0xFF)
        {
            return sign;
        }
        // 1 / (s * 2^(e - 127)) = (2 / s) * 2^(126 - (e - 127)).
        const auto result = static_cast<std::int32_t>(253 - exponent);
        if (result <= 0)
        {
            return sign;
        }
        const std::uint32_t fraction = ReciprocalTable[(bits & FractionMask) >> 12];
        return sign | (static_cast<std::uint32_t>(result) << 23) | (fraction << (23 - EstimateBits));
    }

    std::uint32_t reciprocalSqrtEstimate(std::uint32_t bits) noexcept
    {
        const std::uint32_t sign = bits & SignBit;
        const std::uint32_t exponent = (bits & ExponentMask) >> 23;
        if (isNaN(bits))
        {
            return bits | QuietBit;
        }
        if (exponent == 0)
        {
            return sign | Infinity;
        }
        if (sign != 0)
        {
            return DefaultNaN;
        }
        if (exponent == 0xFF)
        {
            return 0;
        }
        // 1 / sqrt(s * 2^(2k + p)) = (2 / sqrt(s * 2^p)) * 2^(-k - 1), of p the unbiased
        // exponent's lowest bit; a biased exponent's is the other way round.
        const std::int32_t unbiased = static_cast<std::int32_t>(exponent) - 127;
        const auto result = static_cast<std::uint32_t>(126 - (unbiased >> 1));
        const std::array<std::uint16_t, 1024>& table = (exponent & 1) != 0 ? EvenSqrtTable : OddSqrtTable;
        const std::uint32_t fraction = table[(bits & FractionMask) >> 13];
        return (result << 23) | (fraction << (23 - EstimateBits));
    }
}
