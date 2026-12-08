#include "Check.hpp"

#include "bil/Float80.hpp"

#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <print>
#include <vector>

// bil::Float80 against the host's x87, bit for bit, where long double is the x87's format:
// random operands of every class, through the operations bIL's f80 has, in every rounding
// mode. Elsewhere there is nothing to compare with, and the cases only check fixed values.
namespace bjit::tests
{
    namespace
    {
        using bil::Float80;
        using bil::Rounding;

        constexpr bool HostX87 = std::numeric_limits<long double>::digits == 64 && std::numeric_limits<long double>::max_exponent == 16384;

        long double toHost(Float80 value)
        {
            long double host = 0;
            if constexpr (HostX87)
            {
                std::memcpy(&host, &value.Significand, 8);
                std::memcpy(reinterpret_cast<std::byte*>(&host) + 8, &value.Top, 2);
            }
            return host;
        }

        Float80 fromHost(long double host)
        {
            Float80 value;
            if constexpr (HostX87)
            {
                std::memcpy(&value.Significand, &host, 8);
                std::memcpy(&value.Top, reinterpret_cast<const std::byte*>(&host) + 8, 2);
            }
            return value;
        }

        // xorshift64*, so that every run draws the same operands.
        class Draw
        {
        public:
            std::uint64_t next()
            {
                m_State ^= m_State >> 12;
                m_State ^= m_State << 25;
                m_State ^= m_State >> 27;
                return m_State * 0x2545F4914F6CDD1Dull;
            }

            // Mostly ordinary values near one another, some at the ends of the exponent's
            // range, denormals, zeros, infinities, NaNs and unnormals.
            Float80 operand()
            {
                const std::uint64_t kind = next() % 32;
                const std::uint16_t sign = (next() & 1) != 0 ? 0x8000 : 0;
                std::uint64_t significand = next() | (std::uint64_t{ 1 } << 63);
                // Short significands too, which make exact and halfway cases.
                if ((next() & 3) == 0)
                {
                    significand &= ~((std::uint64_t{ 1 } << (next() % 64)) - 1);
                    significand |= std::uint64_t{ 1 } << 63;
                }
                std::uint32_t exponent = 16383 - 40 + static_cast<std::uint32_t>(next() % 80);
                if (kind == 0)
                {
                    return { 0, sign };
                }
                if (kind == 1)
                {
                    return { std::uint64_t{ 1 } << 63, static_cast<std::uint16_t>(sign | 0x7FFF) };
                }
                if (kind == 2)
                {
                    return { significand | (std::uint64_t{ 1 } << 62), static_cast<std::uint16_t>(sign | 0x7FFF) };
                }
                if (kind == 3)
                {
                    // Signaling, its payload not zero.
                    return { (significand & ~(std::uint64_t{ 1 } << 62)) | 1, static_cast<std::uint16_t>(sign | 0x7FFF) };
                }
                if (kind == 4)
                {
                    return { significand >> (1 + next() % 63), sign };
                }
                if (kind == 5)
                {
                    exponent = 1 + static_cast<std::uint32_t>(next() % 80);
                }
                if (kind == 6)
                {
                    exponent = 0x7FFE - static_cast<std::uint32_t>(next() % 80);
                }
                if (kind == 7)
                {
                    // An unnormal.
                    return { significand >> 1, static_cast<std::uint16_t>(sign | exponent) };
                }
                return { significand, static_cast<std::uint16_t>(sign | exponent) };
            }

        private:
            std::uint64_t m_State = 0x9E3779B97F4A7C15ull;
        };

        constexpr int HostRoundingTable[] = { FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO };

        // The control word with exceptions masked, PC and RC as given.
        constexpr std::uint16_t controlWord(std::uint32_t precision, Rounding rounding)
        {
            return static_cast<std::uint16_t>(0x7F | (precision << 8) | (static_cast<std::uint32_t>(rounding) << 10));
        }

        void loadControl([[maybe_unused]] std::uint16_t word)
        {
#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
            asm volatile("fldcw %0" : : "m"(word));
#endif
        }

        // The host's x87 under the control word, its result as an f80.
        template <typename Operation>
        Float80 onHost(std::uint16_t word, Operation operation)
        {
            loadControl(word);
            const long double result = operation();
            loadControl(controlWord(3, Rounding::Nearest));
            return fromHost(result);
        }

        template <typename Operation>
        Float80 onHost(Rounding rounding, Operation operation)
        {
            return onHost(controlWord(3, rounding), operation);
        }

        std::uint32_t s_Failures = 0;

        void expect(bool same, const char* name, Float80 left, Float80 right, Float80 got, Float80 wanted)
        {
            if (same || s_Failures++ >= 8)
            {
                return;
            }
            std::println(stderr, "{} {:04X}:{:016X} {:04X}:{:016X}: {:04X}:{:016X}, the x87 {:04X}:{:016X}", name, left.Top, left.Significand, right.Top, right.Significand, got.Top, got.Significand, wanted.Top, wanted.Significand);
        }

        const TestCase s_Arithmetic("f80 arithmetic is the x87's, bit for bit, at every precision and rounding", []
        {
            if constexpr (!HostX87)
            {
                check(Float80::add({ std::uint64_t{ 1 } << 63, 0x3FFF }, { std::uint64_t{ 1 } << 63, 0x3FFF }) == Float80{ std::uint64_t{ 1 } << 63, 0x4000 }, "1 + 1 == 2");
                return;
            }
            s_Failures = 0;
            Draw draw;
            for (std::uint32_t i = 0; i < 200'000; i++)
            {
                const Float80 left = draw.operand();
                const Float80 right = draw.operand();
                const auto rounding = static_cast<Rounding>(i % 4);
                // PC 00, 10 and 11 in turn: 24, 53 and 64 bits.
                constexpr std::uint32_t PrecisionTable[] = { 0, 2, 3 };
                const std::uint16_t word = controlWord(PrecisionTable[(i / 4) % 3], rounding);
                const bil::Control control = bil::Control::fromWord(word);
                volatile long double a = toHost(left);
                volatile long double b = toHost(right);
                const Float80 sum = Float80::add(left, right, control);
                expect(sum == onHost(word, [&]
                {
                    return a + b;
                }),
                       "add", left, right, sum, onHost(word, [&]
                {
                    return a + b;
                }));
                const Float80 difference = Float80::subtract(left, right, control);
                expect(difference == onHost(word, [&]
                {
                    return a - b;
                }),
                       "subtract", left, right, difference, onHost(word, [&]
                {
                    return a - b;
                }));
                const Float80 product = Float80::multiply(left, right, control);
                expect(product == onHost(word, [&]
                {
                    return a * b;
                }),
                       "multiply", left, right, product, onHost(word, [&]
                {
                    return a * b;
                }));
                const Float80 quotient = Float80::divide(left, right, control);
                expect(quotient == onHost(word, [&]
                {
                    return a / b;
                }),
                       "divide", left, right, quotient, onHost(word, [&]
                {
                    return a / b;
                }));
                const Float80 root = Float80::squareRoot(left, control);
                expect(root == onHost(word, [&]
                {
                    return std::sqrt(a);
                }),
                       "squareRoot", left, left, root, onHost(word, [&]
                {
                    return std::sqrt(a);
                }));
                const Float80 integral = Float80::roundToIntegral(left, rounding);
                expect(integral == onHost(rounding, [&]
                {
                    return std::nearbyint(a);
                }),
                       "roundToIntegral", left, left, integral, onHost(rounding, [&]
                {
                    return std::nearbyint(a);
                }));
            }
            check(s_Failures == 0, "every result is the x87's");
        });

        const TestCase s_Exact("f80 remainders, scaling and comparisons are the x87's", []
        {
            if constexpr (!HostX87)
            {
                return;
            }
            s_Failures = 0;
            Draw draw;
            for (std::uint32_t i = 0; i < 100'000; i++)
            {
                const Float80 left = draw.operand();
                const Float80 right = draw.operand();
                volatile long double a = toHost(left);
                volatile long double b = toHost(right);
                const Float80 truncated = Float80::remainder(left, right, false);
                expect(truncated == onHost(Rounding::Nearest, [&]
                {
                    return std::fmod(a, b);
                }),
                       "remainder", left, right, truncated, onHost(Rounding::Nearest, [&]
                {
                    return std::fmod(a, b);
                }));
                const Float80 nearest = Float80::remainder(left, right, true);
                expect(nearest == onHost(Rounding::Nearest, [&]
                {
                    return std::remainder(a, b);
                }),
                       "remainder nearest", left, right, nearest, onHost(Rounding::Nearest, [&]
                {
                    return std::remainder(a, b);
                }));
                // FSCALE's power is small here, its operand's integer part.
                const Float80 power = Float80::fromInteger(static_cast<std::int64_t>(draw.next() % 200) - 100);
                volatile long double p = toHost(power);
                const Float80 scaled = Float80::scale(left, power);
                expect(scaled == onHost(Rounding::Nearest, [&]
                {
                    return std::scalbn(a, static_cast<int>(p));
                }),
                       "scale", left, power, scaled, onHost(Rounding::Nearest, [&]
                {
                    return std::scalbn(a, static_cast<int>(p));
                }));
                const bool ordered = !std::isnan(a) && !std::isnan(b);
                expect(Float80::equal(left, right) == (ordered && a == b), "equal", left, right, {}, {});
                expect(Float80::less(left, right) == (ordered && a < b), "less", left, right, {}, {});
                expect(Float80::lessEqual(left, right) == (ordered && a <= b), "lessEqual", left, right, {}, {});
            }
            check(s_Failures == 0, "every result is the x87's");
        });

        const TestCase s_Conversions("f80 conversions are the x87's", []
        {
            if constexpr (!HostX87)
            {
                return;
            }
            s_Failures = 0;
            Draw draw;
            for (std::uint32_t i = 0; i < 100'000; i++)
            {
                const Float80 value = draw.operand();
                const auto rounding = static_cast<Rounding>(i % 4);
                volatile long double a = toHost(value);
                std::fesetround(HostRoundingTable[static_cast<std::size_t>(rounding)]);
                const float single = static_cast<float>(a);
                const double wide = static_cast<double>(a);
                std::fesetround(FE_TONEAREST);
                const Float80 singleBits{ Float80::toFloat32(value, rounding), 0 };
                const Float80 wideBits{ Float80::toFloat64(value, rounding), 0 };
                // Where a is a NaN, the host's double converts as SSE does, whose NaN keeps the
                // payload's top bits and quiets it, as the x87's store does.
                expect(singleBits.Significand == std::bit_cast<std::uint32_t>(single), "toFloat32", value, value, singleBits, { std::bit_cast<std::uint32_t>(single), 0 });
                expect(wideBits.Significand == std::bit_cast<std::uint64_t>(wide), "toFloat64", value, value, wideBits, { std::bit_cast<std::uint64_t>(wide), 0 });
                // Back, exactly, as FLD loads them.
                const auto singleIn = static_cast<std::uint32_t>(draw.next());
                const std::uint64_t wideIn = draw.next();
                volatile float s = std::bit_cast<float>(singleIn);
                volatile double d = std::bit_cast<double>(wideIn);
                expect(Float80::fromFloat32(singleIn) == fromHost(static_cast<long double>(s)), "fromFloat32", { singleIn, 0 }, {}, Float80::fromFloat32(singleIn), fromHost(static_cast<long double>(s)));
                expect(Float80::fromFloat64(wideIn) == fromHost(static_cast<long double>(d)), "fromFloat64", { wideIn, 0 }, {}, Float80::fromFloat64(wideIn), fromHost(static_cast<long double>(d)));
                const auto integer = static_cast<std::int64_t>(draw.next() >> (draw.next() % 64));
                volatile std::int64_t n = (draw.next() & 1) != 0 ? -integer : integer;
                expect(Float80::fromInteger(n) == fromHost(static_cast<long double>(n)), "fromInteger", {}, {}, Float80::fromInteger(n), fromHost(static_cast<long double>(n)));
                // Truncated, in range; out of it, the most negative, as FISTTP gives.
                if (!std::isnan(a) && std::fabs(a) < 0x1p63L)
                {
                    const auto truncated = static_cast<std::uint64_t>(static_cast<std::int64_t>(a));
                    expect(Float80::toInteger(value, 64) == truncated, "toInteger", value, value, { Float80::toInteger(value, 64), 0 }, { truncated, 0 });
                }
                else
                {
                    expect(Float80::toInteger(value, 64) == std::uint64_t{ 1 } << 63, "toInteger", value, value, { Float80::toInteger(value, 64), 0 }, { std::uint64_t{ 1 } << 63, 0 });
                }
            }
            check(s_Failures == 0, "every result is the x87's");
        });

        // An IEEE single's or double's bits rounded from an f80 as the host's float or
        // double gives them under rounding.
        template <typename F>
        F hostNarrow(long double value, Rounding rounding)
        {
            std::fesetround(HostRoundingTable[static_cast<std::size_t>(rounding)]);
            volatile F narrowed = static_cast<F>(value);
            std::fesetround(FE_TONEAREST);
            return narrowed;
        }

        const TestCase s_Binary("f32 and f64 arithmetic in Float80 rounds once to their formats", []
        {
            // Products of singles are exact as f80s: rounding them once to a single, as the
            // host converts, is the single's own product, denormals and overflow included.
            Draw draw;
            std::uint32_t failures = 0;
            for (std::uint32_t i = 0; i < 100'000; i++)
            {
                const auto rounding = static_cast<Rounding>(i % 4);
                const auto left = static_cast<std::uint32_t>(draw.next());
                const auto right = static_cast<std::uint32_t>(draw.next());
                const Float80 product = Float80::multiply(Float80::fromFloat32(left), Float80::fromFloat32(right), bil::Control::binary32(rounding));
                volatile float a = std::bit_cast<float>(left);
                volatile float b = std::bit_cast<float>(right);
                const auto exact = static_cast<long double>(a) * static_cast<long double>(b);
                const float wanted = hostNarrow<float>(exact, rounding);
                const std::uint32_t got = Float80::toFloat32(product, rounding);
                if (!std::isnan(wanted) && got != std::bit_cast<std::uint32_t>(wanted) && failures++ < 8)
                {
                    std::println(stderr, "binary32 multiply {:08X} {:08X}: {:08X}, the host {:08X}", left, right, got, std::bit_cast<std::uint32_t>(wanted));
                }
            }
            check(failures == 0, "every single's product is the host's");
            // 1 + 2^-60 is 1 as a double, and 2^-1074 the least denormal: half of it rounds
            // to even, zero, and up, to it.
            const Float80 one = Float80::fromFloat64(0x3FF0000000000000);
            const Float80 tiny = Float80::fromFloat64(0x3C30000000000000);
            check(Float80::toFloat64(Float80::add(one, tiny, bil::Control::binary64(Rounding::Nearest))) == 0x3FF0000000000000, "1 + 2^-60 is 1");
            check(Float80::toFloat64(Float80::add(one, tiny, bil::Control::binary64(Rounding::Up))) == 0x3FF0000000000001, "rounded up, 1 + 2^-52");
            const Float80 least = Float80::fromFloat64(1);
            const Float80 half = Float80::fromFloat64(0x3FE0000000000000);
            check(Float80::toFloat64(Float80::multiply(least, half, bil::Control::binary64(Rounding::Nearest))) == 0, "half the least denormal is zero");
            check(Float80::toFloat64(Float80::multiply(least, half, bil::Control::binary64(Rounding::Up))) == 1, "and rounded up, the least denormal");
        });
    }
}
