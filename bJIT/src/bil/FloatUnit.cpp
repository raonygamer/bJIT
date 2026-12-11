#include "bil/Estimate.hpp"
#include "bil/HandlerTable.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>

// The interpreter's float handlers. f32 and f64 arithmetic runs on the host's float and
// double where MXCSR asks for what the host does by default, rounding to nearest without
// DAZ or FTZ, and its result is no NaN; otherwise Float80 computes it, rounded once to the
// format, with SSE's NaNs: the first operand's where it is one, quieted, and for an invalid
// operation the negative quiet NaN. f80 is Float80's, the same on every host, and its
// transcendentals are computed as f64s'.
namespace bjit::bil::handlers
{
    namespace
    {
        struct FAdd
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return left + right;
            }
        };

        struct FSub
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return left - right;
            }
        };

        struct FMul
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return left * right;
            }
        };

        struct FDiv
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return left / right;
            }
        };

        struct FMin
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return left < right ? left : right;
            }
        };

        struct FMax
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return left > right ? left : right;
            }
        };

        struct FScale
        {
            template <typename F>
            static F apply(F value, F scale) noexcept
            {
                if (std::isnan(scale))
                {
                    return scale;
                }
                // Past these, every finite value is already zero or infinite.
                const F clamped = std::fmax(std::fmin(std::trunc(scale), F(100'000)), F(-100'000));
                return std::ldexp(value, static_cast<int>(clamped));
            }
        };

        // The remainder of a division, exact in F as in any format, by Float80's: the
        // library's fmod and remainder compute it on the x87 in places, GCC's inlined as
        // FPREM loops among them, and bJIT's code keeps off the x87.
        template <typename F>
        F remainderOf(F left, F right, bool nearest) noexcept
        {
            if constexpr (std::is_same_v<F, float>)
            {
                const Float80 result = Float80::remainder(Float80::fromFloat32(std::bit_cast<std::uint32_t>(left)), Float80::fromFloat32(std::bit_cast<std::uint32_t>(right)), nearest);
                return std::bit_cast<float>(Float80::toFloat32(result));
            }
            else
            {
                const Float80 result = Float80::remainder(Float80::fromFloat64(std::bit_cast<std::uint64_t>(left)), Float80::fromFloat64(std::bit_cast<std::uint64_t>(right)), nearest);
                return std::bit_cast<double>(Float80::toFloat64(result));
            }
        }

        struct FRem
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return remainderOf(left, right, false);
            }
        };

        struct FRemNearest
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return remainderOf(left, right, true);
            }
        };

        struct FAtan2
        {
            template <typename F>
            static F apply(F y, F x) noexcept
            {
                return std::atan2(y, x);
            }
        };

        // Negation and absolute value change the sign bit alone, NaNs included: an f80's is
        // bit 15 of its high half.
        template <bool Absolute>
        struct Sign
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                Cell cell = frame.Values[instruction->Operands[0]];
                std::uint64_t& word = std::is_same_v<F, Float80> ? cell.High : cell.Low;
                const std::uint64_t bit = std::uint64_t{ 1 } << (std::is_same_v<F, Float80> ? 15 : sizeof(F) * 8 - 1);
                word = Absolute ? word & ~bit : word ^ bit;
                frame.Values[instruction->Result] = cell;
                return instruction + 1;
            }
        };

        // Singles' as SSE's estimates, others' exact.
        struct FRecip
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                if constexpr (std::is_same_v<F, float>)
                {
                    return std::bit_cast<float>(reciprocalEstimate(std::bit_cast<std::uint32_t>(value)));
                }
                else
                {
                    return F(1) / value;
                }
            }
        };

        struct FRSqrt
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                if constexpr (std::is_same_v<F, float>)
                {
                    return std::bit_cast<float>(reciprocalSqrtEstimate(std::bit_cast<std::uint32_t>(value)));
                }
                else
                {
                    return F(1) / std::sqrt(value);
                }
            }
        };

        struct FSin
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return std::sin(value);
            }
        };

        struct FCos
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return std::cos(value);
            }
        };

        struct FTan
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return std::tan(value);
            }
        };

        struct FLog2
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return std::log2(value);
            }
        };

        struct FExp2
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return std::exp2(value);
            }
        };

        template <typename Operation>
        struct Unary
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                putFloat<F>(frame, instruction->Result, Operation::template apply<F>(getFloat<F>(frame, instruction->Operands[0])));
                return instruction + 1;
            }
        };

        template <typename Operation>
        struct Binary
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const F left = getFloat<F>(frame, instruction->Operands[0]);
                const F right = getFloat<F>(frame, instruction->Operands[1]);
                putFloat<F>(frame, instruction->Result, Operation::template apply<F>(left, right));
                return instruction + 1;
            }
        };

        // MXCSR's fields.
        constexpr std::uint32_t DenormalsAreZero = 1u << 6;
        constexpr std::uint32_t FlushToZero = 1u << 15;
        constexpr std::uint32_t RoundingShift = 13;
        constexpr std::uint32_t HostDefault = DenormalsAreZero | FlushToZero | (3u << RoundingShift);

        // IEEE's binary32 and binary64, as Float80 computes in them.
        template <typename F>
        struct Format;

        template <>
        struct Format<float>
        {
            static constexpr std::uint32_t Quiet = 1u << 22;

            static Control control(Rounding mode) noexcept
            {
                return Control::binary32(mode);
            }

            static Float80 widen(std::uint64_t bits) noexcept
            {
                return Float80::fromFloat32(static_cast<std::uint32_t>(bits));
            }

            static std::uint64_t narrow(Float80 value, Rounding mode) noexcept
            {
                return Float80::toFloat32(value, mode);
            }
        };

        template <>
        struct Format<double>
        {
            static constexpr std::uint64_t Quiet = std::uint64_t{ 1 } << 51;

            static Control control(Rounding mode) noexcept
            {
                return Control::binary64(mode);
            }

            static Float80 widen(std::uint64_t bits) noexcept
            {
                return Float80::fromFloat64(bits);
            }

            static std::uint64_t narrow(Float80 value, Rounding mode) noexcept
            {
                return Float80::toFloat64(value, mode);
            }
        };

        template <typename F>
        F floatOf(std::uint64_t bits) noexcept
        {
            return std::bit_cast<F>(static_cast<FloatBitType<F>>(bits));
        }

        template <typename F>
        bool isNaNBits(std::uint64_t bits) noexcept
        {
            return std::isnan(floatOf<F>(bits));
        }

        // A v128's f32 lanes: two to each half of its cell, the lower lane low.
        constexpr unsigned SingleLaneCount = 4;

        std::uint64_t singleLane(const Cell& cell, unsigned lane) noexcept
        {
            return static_cast<std::uint32_t>((lane < 2 ? cell.Low : cell.High) >> (32 * (lane & 1)));
        }

        void putSingleLane(Cell& cell, unsigned lane, std::uint64_t bits) noexcept
        {
            (lane < 2 ? cell.Low : cell.High) |= (bits & 0xFFFFFFFF) << (32 * (lane & 1));
        }

        // An operand as MXCSR has it read: a denormal as zero under DAZ.
        template <typename F>
        Float80 operandIn(std::uint64_t bits, std::uint32_t mxcsr) noexcept
        {
            const F value = std::bit_cast<F>(static_cast<FloatBitType<F>>(bits));
            if ((mxcsr & DenormalsAreZero) != 0 && std::fpclassify(value) == FP_SUBNORMAL)
            {
                return Format<F>::widen(std::bit_cast<FloatBitType<F>>(std::copysign(F(0), value)));
            }
            return Format<F>::widen(bits);
        }

        // result rounded once into F's format as MXCSR says: under FTZ, in f80's exponent
        // range first, and zero where it is below F's least normal, so that an underflow is
        // found after rounding, as SSE finds it.
        template <typename F, typename Compute>
        std::uint64_t inMXCSR(std::uint32_t mxcsr, Compute compute) noexcept
        {
            const auto mode = static_cast<Rounding>((mxcsr >> RoundingShift) & 3);
            if ((mxcsr & FlushToZero) == 0)
            {
                return Format<F>::narrow(compute(Format<F>::control(mode)), mode);
            }
            Control control = Format<F>::control(mode);
            control.LeastExponent = Control{}.LeastExponent;
            control.GreatestExponent = Control{}.GreatestExponent;
            Float80 result = compute(control);
            const Float80 magnitude{ result.Significand, static_cast<std::uint16_t>(result.Top & 0x7FFF) };
            const Float80 least = Format<F>::widen(std::bit_cast<FloatBitType<F>>(std::numeric_limits<F>::min()));
            if (!result.isUnordered() && Float80::less(magnitude, least) && magnitude.Significand != 0)
            {
                result = { 0, static_cast<std::uint16_t>(result.Top & 0x8000) };
            }
            return Format<F>::narrow(result, mode);
        }

        // An SSE operation's NaN: the first operand's where it is one, else the second's,
        // quieted.
        template <typename F>
        std::uint64_t propagatedNaN(std::uint64_t first, std::uint64_t second) noexcept
        {
            return (isNaNBits<F>(first) ? first : second) | Format<F>::Quiet;
        }

        template <Float80 (*Operation)(Float80, Float80, Control), typename Host>
        struct RoundedBinary
        {
            // The result's bits, of operands' bits.
            template <typename F>
            static std::uint64_t of(std::uint64_t left, std::uint64_t right, std::uint32_t mxcsr) noexcept
            {
                if ((mxcsr & HostDefault) == 0)
                {
                    const F result = Host::template apply<F>(floatOf<F>(left), floatOf<F>(right));
                    if (!std::isnan(result))
                    {
                        return std::bit_cast<FloatBitType<F>>(result);
                    }
                }
                if (isNaNBits<F>(left) || isNaNBits<F>(right))
                {
                    return propagatedNaN<F>(left, right);
                }
                const Float80 x = operandIn<F>(left, mxcsr);
                const Float80 y = operandIn<F>(right, mxcsr);
                return inMXCSR<F>(mxcsr, [&](Control control)
                {
                    return Operation(x, y, control);
                });
            }

            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const auto mxcsr = get<std::uint32_t>(frame, instruction->Operands[2]);
                frame.Values[instruction->Result] = { of<F>(frame.Values[instruction->Operands[0]].Low, frame.Values[instruction->Operands[1]].Low, mxcsr), 0 };
                return instruction + 1;
            }

            // A v128's four f32 lanes, each as run's.
            static const Instruction* runLanes(const Instruction* instruction, Frame& frame) noexcept
            {
                const Cell left = frame.Values[instruction->Operands[0]];
                const Cell right = frame.Values[instruction->Operands[1]];
                const auto mxcsr = get<std::uint32_t>(frame, instruction->Operands[2]);
                Cell result{};
                for (unsigned lane = 0; lane < SingleLaneCount; lane++)
                {
                    putSingleLane(result, lane, of<float>(singleLane(left, lane), singleLane(right, lane), mxcsr));
                }
                frame.Values[instruction->Result] = result;
                return instruction + 1;
            }
        };

        struct RoundedSquareRoot
        {
            template <typename F>
            static std::uint64_t of(std::uint64_t operand, std::uint32_t mxcsr) noexcept
            {
                if ((mxcsr & HostDefault) == 0)
                {
                    const F result = std::sqrt(floatOf<F>(operand));
                    if (!std::isnan(result))
                    {
                        return std::bit_cast<FloatBitType<F>>(result);
                    }
                }
                if (isNaNBits<F>(operand))
                {
                    return operand | Format<F>::Quiet;
                }
                const Float80 x = operandIn<F>(operand, mxcsr);
                return inMXCSR<F>(mxcsr, [&](Control control)
                {
                    return Float80::squareRoot(x, control);
                });
            }

            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const auto mxcsr = get<std::uint32_t>(frame, instruction->Operands[1]);
                frame.Values[instruction->Result] = { of<F>(frame.Values[instruction->Operands[0]].Low, mxcsr), 0 };
                return instruction + 1;
            }

            static const Instruction* runLanes(const Instruction* instruction, Frame& frame) noexcept
            {
                const Cell operand = frame.Values[instruction->Operands[0]];
                const auto mxcsr = get<std::uint32_t>(frame, instruction->Operands[1]);
                Cell result{};
                for (unsigned lane = 0; lane < SingleLaneCount; lane++)
                {
                    putSingleLane(result, lane, of<float>(singleLane(operand, lane), mxcsr));
                }
                frame.Values[instruction->Result] = result;
                return instruction + 1;
            }
        };

        template <typename F>
        F roundBy(F value, std::uint32_t mode) noexcept
        {
            switch (mode & 3)
            {
            case 0:
                return std::nearbyint(value);
            case 1:
                return std::floor(value);
            case 2:
                return std::ceil(value);
            default:
                return std::trunc(value);
            }
        }

        struct Round
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const F value = getFloat<F>(frame, instruction->Operands[0]);
                putFloat<F>(frame, instruction->Result, roundBy(value, get<std::uint32_t>(frame, instruction->Operands[1])));
                return instruction + 1;
            }
        };

        template <typename Predicate>
        struct Compare
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const F left = getFloat<F>(frame, instruction->Operands[0]);
                const F right = getFloat<F>(frame, instruction->Operands[1]);
                put<bool>(frame, instruction->Result, Predicate::apply(left, right));
                return instruction + 1;
            }
        };

        struct Equal
        {
            template <typename F>
            static bool apply(F left, F right) noexcept
            {
                return left == right;
            }
        };

        struct Less
        {
            template <typename F>
            static bool apply(F left, F right) noexcept
            {
                return left < right;
            }
        };

        struct LessEqual
        {
            template <typename F>
            static bool apply(F left, F right) noexcept
            {
                return left <= right;
            }
        };

        struct Unordered
        {
            template <typename F>
            static bool apply(F left, F right) noexcept
            {
                return std::isnan(left) || std::isnan(right);
            }
        };

        // To a signed integer of Auxiliary bits, truncated; NaN and values out of range give
        // the most negative.
        struct ToInt
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const F value = getFloat<F>(frame, instruction->Operands[0]);
                const unsigned width = instruction->Auxiliary;
                const F limit = std::ldexp(F(1), static_cast<int>(width - 1));
                std::uint64_t result = std::uint64_t{ 1 } << (width - 1);
                if (value > -limit - 1 && value < limit)
                {
                    result = static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
                }
                frame.Values[instruction->Result] = { result & lowBits(width), 0 };
                return instruction + 1;
            }
        };

        // From a signed integer of Auxiliary bits, rounded by operand 1.
        struct FromInt
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const unsigned shift = 64 - instruction->Auxiliary;
                const std::int64_t value = static_cast<std::int64_t>(frame.Values[instruction->Operands[0]].Low << shift) >> shift;
                const auto mode = static_cast<Rounding>(get<std::uint32_t>(frame, instruction->Operands[1]) & 3);
                frame.Values[instruction->Result] = { Format<F>::narrow(Float80::fromInteger(value), mode), 0 };
                return instruction + 1;
            }
        };

        // To the result's type from the operand's, which Auxiliary is, rounded once in the
        // environment: from f80, as the control word's RC says; between f32 and f64, as
        // MXCSR says, a widening exact but for DAZ.
        struct Convert
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const auto environment = get<std::uint32_t>(frame, instruction->Operands[1]);
                if (static_cast<Type>(instruction->Auxiliary) == Type::F80)
                {
                    const auto mode = static_cast<Rounding>((environment >> 10) & 3);
                    frame.Values[instruction->Result] = { Format<F>::narrow(getFloat80(frame, instruction->Operands[0]), mode), 0 };
                    return instruction + 1;
                }
                using From = std::conditional_t<std::is_same_v<F, float>, double, float>;
                const std::uint64_t operand = frame.Values[instruction->Operands[0]].Low;
                if ((environment & HostDefault) == 0 && !isNaNBits<From>(operand))
                {
                    putFloat<F>(frame, instruction->Result, static_cast<F>(getFloat<From>(frame, instruction->Operands[0])));
                    return instruction + 1;
                }
                if (isNaNBits<From>(operand))
                {
                    // Quiet, its payload's top bits kept, as Float80 converts it.
                    frame.Values[instruction->Result] = { Format<F>::narrow(Format<From>::widen(operand), Rounding::Nearest), 0 };
                    return instruction + 1;
                }
                const Float80 value = operandIn<From>(operand, environment);
                frame.Values[instruction->Result] = { inMXCSR<F>(environment, [&](Control control)
                {
                    return Float80::round(value, control);
                }),
                                                      0 };
                return instruction + 1;
            }
        };

        // f80s, as Float80 computes them.
        Float80 asFloat80(const Frame& frame, std::uint32_t value, Type type) noexcept
        {
            if (type == Type::F32)
            {
                return Float80::fromFloat32(get<std::uint32_t>(frame, value));
            }
            return Float80::fromFloat64(get<std::uint64_t>(frame, value));
        }

        const Instruction* convertTo80(const Instruction* instruction, Frame& frame) noexcept
        {
            putFloat80(frame, instruction->Result, asFloat80(frame, instruction->Operands[0], static_cast<Type>(instruction->Auxiliary)));
            return instruction + 1;
        }

        // In the control word's PC and RC.
        template <Float80 (*Operation)(Float80, Float80, Control)>
        const Instruction* binary80(const Instruction* instruction, Frame& frame) noexcept
        {
            const Control control = Control::fromWord(get<std::uint16_t>(frame, instruction->Operands[2]));
            putFloat80(frame, instruction->Result, Operation(getFloat80(frame, instruction->Operands[0]), getFloat80(frame, instruction->Operands[1]), control));
            return instruction + 1;
        }

        const Instruction* squareRoot80(const Instruction* instruction, Frame& frame) noexcept
        {
            const Control control = Control::fromWord(get<std::uint16_t>(frame, instruction->Operands[1]));
            putFloat80(frame, instruction->Result, Float80::squareRoot(getFloat80(frame, instruction->Operands[0]), control));
            return instruction + 1;
        }

        const Instruction* scale80(const Instruction* instruction, Frame& frame) noexcept
        {
            putFloat80(frame, instruction->Result, Float80::scale(getFloat80(frame, instruction->Operands[0]), getFloat80(frame, instruction->Operands[1])));
            return instruction + 1;
        }

        template <bool Nearest>
        const Instruction* remainder80(const Instruction* instruction, Frame& frame) noexcept
        {
            putFloat80(frame, instruction->Result, Float80::remainder(getFloat80(frame, instruction->Operands[0]), getFloat80(frame, instruction->Operands[1]), Nearest));
            return instruction + 1;
        }

        const Instruction* round80(const Instruction* instruction, Frame& frame) noexcept
        {
            const auto rounding = static_cast<Rounding>(get<std::uint32_t>(frame, instruction->Operands[1]) & 3);
            putFloat80(frame, instruction->Result, Float80::roundToIntegral(getFloat80(frame, instruction->Operands[0]), rounding));
            return instruction + 1;
        }

        template <bool (*Predicate)(Float80, Float80)>
        const Instruction* compare80(const Instruction* instruction, Frame& frame) noexcept
        {
            put<bool>(frame, instruction->Result, Predicate(getFloat80(frame, instruction->Operands[0]), getFloat80(frame, instruction->Operands[1])));
            return instruction + 1;
        }

        bool unordered80(Float80 left, Float80 right) noexcept
        {
            return left.isUnordered() || right.isUnordered();
        }

        const Instruction* toInteger80(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { Float80::toInteger(getFloat80(frame, instruction->Operands[0]), instruction->Auxiliary), 0 };
            return instruction + 1;
        }

        const Instruction* fromInteger80(const Instruction* instruction, Frame& frame) noexcept
        {
            const unsigned shift = 64 - instruction->Auxiliary;
            const std::int64_t value = static_cast<std::int64_t>(frame.Values[instruction->Operands[0]].Low << shift) >> shift;
            putFloat80(frame, instruction->Result, Float80::fromInteger(value));
            return instruction + 1;
        }

        // The transcendentals, as f64s'.
        template <typename Operation>
        const Instruction* unary80(const Instruction* instruction, Frame& frame) noexcept
        {
            const double value = std::bit_cast<double>(Float80::toFloat64(getFloat80(frame, instruction->Operands[0])));
            putFloat80(frame, instruction->Result, Float80::fromFloat64(std::bit_cast<std::uint64_t>(Operation::template apply<double>(value))));
            return instruction + 1;
        }

        template <typename Operation>
        const Instruction* binaryAsDouble80(const Instruction* instruction, Frame& frame) noexcept
        {
            const double left = std::bit_cast<double>(Float80::toFloat64(getFloat80(frame, instruction->Operands[0])));
            const double right = std::bit_cast<double>(Float80::toFloat64(getFloat80(frame, instruction->Operands[1])));
            putFloat80(frame, instruction->Result, Float80::fromFloat64(std::bit_cast<std::uint64_t>(Operation::template apply<double>(left, right))));
            return instruction + 1;
        }

        // FRoundPrecision: see Opcode.
        const Instruction* roundPrecision(const Instruction* instruction, Frame& frame) noexcept
        {
            constexpr std::uint32_t PrecisionShift = 8;
            constexpr std::uint64_t Dropped = (std::uint64_t{ 1 } << 29) - 1;
            std::uint64_t bits = frame.Values[instruction->Operands[0]].Low;
            if (((get<std::uint32_t>(frame, instruction->Operands[1]) >> PrecisionShift) & 3) == 0)
            {
                bits = (bits + (Dropped >> 1) + ((bits >> 29) & 1)) & ~Dropped;
            }
            frame.Values[instruction->Result] = { bits, 0 };
            return instruction + 1;
        }

        // Memory's 80-bit format and an f64, of no f80 value: as Float80 converts.
        const Instruction* fromExtended(const Instruction* instruction, Frame& frame) noexcept
        {
            const Float80 value{ frame.Values[instruction->Operands[0]].Low, static_cast<std::uint16_t>(frame.Values[instruction->Operands[1]].Low) };
            const auto mode = static_cast<Rounding>((get<std::uint32_t>(frame, instruction->Operands[2]) >> 10) & 3);
            frame.Values[instruction->Result] = { Float80::toFloat64(value, mode), 0 };
            return instruction + 1;
        }

        const Instruction* toExtendedLow(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { Float80::fromFloat64(frame.Values[instruction->Operands[0]].Low).Significand, 0 };
            return instruction + 1;
        }

        const Instruction* toExtendedHigh(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { Float80::fromFloat64(frame.Values[instruction->Operands[0]].Low).Top, 0 };
            return instruction + 1;
        }

        template <typename Form>
        TypeRow floatRow() noexcept
        {
            TypeRow table{};
            table[at(Type::F32)] = &Form::template run<float>;
            table[at(Type::F64)] = &Form::template run<double>;
            return table;
        }
    }

    void addFloatUnit(HandlerTable& table)
    {
        table[at(Opcode::FAdd)] = floatRow<RoundedBinary<&Float80::add, FAdd>>();
        table[at(Opcode::FSub)] = floatRow<RoundedBinary<&Float80::subtract, FSub>>();
        table[at(Opcode::FMul)] = floatRow<RoundedBinary<&Float80::multiply, FMul>>();
        table[at(Opcode::FDiv)] = floatRow<RoundedBinary<&Float80::divide, FDiv>>();
        table[at(Opcode::FMin)] = floatRow<Binary<FMin>>();
        table[at(Opcode::FMax)] = floatRow<Binary<FMax>>();
        table[at(Opcode::FScale)] = floatRow<Binary<FScale>>();
        table[at(Opcode::FRem)] = floatRow<Binary<FRem>>();
        table[at(Opcode::FRemNearest)] = floatRow<Binary<FRemNearest>>();
        table[at(Opcode::FAtan2)] = floatRow<Binary<FAtan2>>();
        table[at(Opcode::FSqrt)] = floatRow<RoundedSquareRoot>();
        table[at(Opcode::FNeg)] = floatRow<Sign<false>>();
        table[at(Opcode::FAbs)] = floatRow<Sign<true>>();
        table[at(Opcode::FRecip)] = floatRow<Unary<FRecip>>();
        table[at(Opcode::FRSqrt)] = floatRow<Unary<FRSqrt>>();
        table[at(Opcode::FSin)] = floatRow<Unary<FSin>>();
        table[at(Opcode::FCos)] = floatRow<Unary<FCos>>();
        table[at(Opcode::FTan)] = floatRow<Unary<FTan>>();
        table[at(Opcode::FLog2)] = floatRow<Unary<FLog2>>();
        table[at(Opcode::FExp2)] = floatRow<Unary<FExp2>>();
        table[at(Opcode::FRound)] = floatRow<Round>();
        table[at(Opcode::FRoundPrecision)][at(Type::F64)] = &roundPrecision;
        table[at(Opcode::FCmpEqual)] = floatRow<Compare<Equal>>();
        table[at(Opcode::FCmpLess)] = floatRow<Compare<Less>>();
        table[at(Opcode::FCmpLessEqual)] = floatRow<Compare<LessEqual>>();
        table[at(Opcode::FCmpUnordered)] = floatRow<Compare<Unordered>>();
        // By the operand's type; the result's width is in Auxiliary.
        table[at(Opcode::FloatToInt)] = floatRow<ToInt>();
        // By the result's type; the operand's width is in Auxiliary.
        table[at(Opcode::IntToFloat)] = floatRow<FromInt>();
        table[at(Opcode::FConvert)] = floatRow<Convert>();
        // v128s of f32 lanes.
        table[at(Opcode::VFAdd)][at(Type::V128)] = &RoundedBinary<&Float80::add, FAdd>::runLanes;
        table[at(Opcode::VFSub)][at(Type::V128)] = &RoundedBinary<&Float80::subtract, FSub>::runLanes;
        table[at(Opcode::VFMul)][at(Type::V128)] = &RoundedBinary<&Float80::multiply, FMul>::runLanes;
        table[at(Opcode::VFDiv)][at(Type::V128)] = &RoundedBinary<&Float80::divide, FDiv>::runLanes;
        table[at(Opcode::VFSqrt)][at(Type::V128)] = &RoundedSquareRoot::runLanes;
        // f80s.
        table[at(Opcode::FAdd)][at(Type::F80)] = &binary80<&Float80::add>;
        table[at(Opcode::FSub)][at(Type::F80)] = &binary80<&Float80::subtract>;
        table[at(Opcode::FMul)][at(Type::F80)] = &binary80<&Float80::multiply>;
        table[at(Opcode::FDiv)][at(Type::F80)] = &binary80<&Float80::divide>;
        table[at(Opcode::FSqrt)][at(Type::F80)] = &squareRoot80;
        table[at(Opcode::FScale)][at(Type::F80)] = &scale80;
        table[at(Opcode::FRem)][at(Type::F80)] = &remainder80<false>;
        table[at(Opcode::FRemNearest)][at(Type::F80)] = &remainder80<true>;
        table[at(Opcode::FNeg)][at(Type::F80)] = &Sign<false>::run<Float80>;
        table[at(Opcode::FAbs)][at(Type::F80)] = &Sign<true>::run<Float80>;
        table[at(Opcode::FRound)][at(Type::F80)] = &round80;
        table[at(Opcode::FCmpEqual)][at(Type::F80)] = &compare80<&Float80::equal>;
        table[at(Opcode::FCmpLess)][at(Type::F80)] = &compare80<&Float80::less>;
        table[at(Opcode::FCmpLessEqual)][at(Type::F80)] = &compare80<&Float80::lessEqual>;
        table[at(Opcode::FCmpUnordered)][at(Type::F80)] = &compare80<&unordered80>;
        table[at(Opcode::FloatToInt)][at(Type::F80)] = &toInteger80;
        table[at(Opcode::IntToFloat)][at(Type::F80)] = &fromInteger80;
        table[at(Opcode::FConvert)][at(Type::F80)] = &convertTo80;
        table[at(Opcode::FSin)][at(Type::F80)] = &unary80<FSin>;
        table[at(Opcode::FCos)][at(Type::F80)] = &unary80<FCos>;
        table[at(Opcode::FTan)][at(Type::F80)] = &unary80<FTan>;
        table[at(Opcode::FLog2)][at(Type::F80)] = &unary80<FLog2>;
        table[at(Opcode::FExp2)][at(Type::F80)] = &unary80<FExp2>;
        table[at(Opcode::FAtan2)][at(Type::F80)] = &binaryAsDouble80<FAtan2>;
        table[at(Opcode::FromExtended)][at(Type::F64)] = &fromExtended;
        table[at(Opcode::ToExtendedLow)][at(Type::I64)] = &toExtendedLow;
        table[at(Opcode::ToExtendedHigh)][at(Type::I16)] = &toExtendedHigh;
    }
}
