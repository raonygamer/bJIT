#include "bil/HandlerTable.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>

// The interpreter's float handlers: f32 and f64 as the host's float and double, which round
// to nearest, ties to even, as the host runs them by default, and f80 as Float80 computes
// it, the same on every host. f80's transcendentals are computed as f64s'.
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

        struct FRem
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return std::fmod(left, right);
            }
        };

        struct FRemNearest
        {
            template <typename F>
            static F apply(F left, F right) noexcept
            {
                return std::remainder(left, right);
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

        struct FSqrt
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return std::sqrt(value);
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

        struct FRecip
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return F(1) / value;
            }
        };

        struct FRSqrt
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                return F(1) / std::sqrt(value);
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

        // Rounds the significand to Immediate bits on the float's bits: adding half of what
        // is dropped, less one unless the bit kept last is set, rounds to nearest with ties
        // to even, and a carry out of the significand goes on into the exponent, as it should.
        struct Precision
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                {
                    using U = FloatBitType<F>;
                    constexpr unsigned Significand = std::numeric_limits<F>::digits;
                    constexpr unsigned ExponentShift = Significand - 1;
                    constexpr U ExponentMask = static_cast<U>((U{ 1 } << (sizeof(F) * 8 - 1)) - 1) >> ExponentShift;
                    U bits = static_cast<U>(frame.Values[instruction->Operands[0]].Low);
                    const unsigned dropped = Significand - static_cast<unsigned>(instruction->Immediate);
                    if (dropped != 0 && ((bits >> ExponentShift) & ExponentMask) != ExponentMask)
                    {
                        const U half = U{ 1 } << (dropped - 1);
                        const U kept = (bits >> dropped) & 1;
                        bits = static_cast<U>((bits + half - 1 + kept) & ~((U{ 1 } << dropped) - 1));
                    }
                    frame.Values[instruction->Result] = { bits, 0 };
                    return instruction + 1;
                }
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

        // From a signed integer of Auxiliary bits.
        struct FromInt
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const unsigned shift = 64 - instruction->Auxiliary;
                const std::int64_t value = static_cast<std::int64_t>(frame.Values[instruction->Operands[0]].Low << shift) >> shift;
                putFloat<F>(frame, instruction->Result, static_cast<F>(value));
                return instruction + 1;
            }
        };

        // To the result's type from the operand's, which Auxiliary is, rounded once: f32 and
        // f64 by the host's, f80 by Float80's.
        struct Convert
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                if (static_cast<Type>(instruction->Auxiliary) != Type::F80)
                {
                    using From = std::conditional_t<std::is_same_v<F, float>, double, float>;
                    putFloat<F>(frame, instruction->Result, static_cast<F>(getFloat<From>(frame, instruction->Operands[0])));
                    return instruction + 1;
                }
                const Float80 value = getFloat80(frame, instruction->Operands[0]);
                if constexpr (std::is_same_v<F, float>)
                {
                    put<std::uint32_t>(frame, instruction->Result, Float80::toFloat32(value));
                }
                else
                {
                    put<std::uint64_t>(frame, instruction->Result, Float80::toFloat64(value));
                }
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

        template <Float80 (*Operation)(Float80, Float80, Rounding)>
        const Instruction* binary80(const Instruction* instruction, Frame& frame) noexcept
        {
            putFloat80(frame, instruction->Result, Operation(getFloat80(frame, instruction->Operands[0]), getFloat80(frame, instruction->Operands[1]), Rounding::Nearest));
            return instruction + 1;
        }

        const Instruction* squareRoot80(const Instruction* instruction, Frame& frame) noexcept
        {
            putFloat80(frame, instruction->Result, Float80::squareRoot(getFloat80(frame, instruction->Operands[0])));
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

        const Instruction* precision80(const Instruction* instruction, Frame& frame) noexcept
        {
            putFloat80(frame, instruction->Result, Float80::roundSignificand(getFloat80(frame, instruction->Operands[0]), static_cast<unsigned>(instruction->Immediate)));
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

        // An f80 from its parts, and its parts.
        const Instruction* unpackF80(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { frame.Values[instruction->Operands[0]].Low, frame.Values[instruction->Operands[1]].Low & 0xFFFF };
            return instruction + 1;
        }

        const Instruction* packF80Low(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { frame.Values[instruction->Operands[0]].Low, 0 };
            return instruction + 1;
        }

        const Instruction* packF80High(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { frame.Values[instruction->Operands[0]].High & 0xFFFF, 0 };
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
        table[at(Opcode::FAdd)] = floatRow<Binary<FAdd>>();
        table[at(Opcode::FSub)] = floatRow<Binary<FSub>>();
        table[at(Opcode::FMul)] = floatRow<Binary<FMul>>();
        table[at(Opcode::FDiv)] = floatRow<Binary<FDiv>>();
        table[at(Opcode::FMin)] = floatRow<Binary<FMin>>();
        table[at(Opcode::FMax)] = floatRow<Binary<FMax>>();
        table[at(Opcode::FScale)] = floatRow<Binary<FScale>>();
        table[at(Opcode::FRem)] = floatRow<Binary<FRem>>();
        table[at(Opcode::FRemNearest)] = floatRow<Binary<FRemNearest>>();
        table[at(Opcode::FAtan2)] = floatRow<Binary<FAtan2>>();
        table[at(Opcode::FSqrt)] = floatRow<Unary<FSqrt>>();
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
        table[at(Opcode::RoundFloat)] = floatRow<Precision>();
        table[at(Opcode::FCmpEqual)] = floatRow<Compare<Equal>>();
        table[at(Opcode::FCmpLess)] = floatRow<Compare<Less>>();
        table[at(Opcode::FCmpLessEqual)] = floatRow<Compare<LessEqual>>();
        table[at(Opcode::FCmpUnordered)] = floatRow<Compare<Unordered>>();
        // By the operand's type; the result's width is in Auxiliary.
        table[at(Opcode::FloatToInt)] = floatRow<ToInt>();
        // By the result's type; the operand's width is in Auxiliary.
        table[at(Opcode::IntToFloat)] = floatRow<FromInt>();
        table[at(Opcode::FConvert)] = floatRow<Convert>();
        table[at(Opcode::UnpackF80)][at(Type::F80)] = &unpackF80;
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
        table[at(Opcode::RoundFloat)][at(Type::F80)] = &precision80;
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
        table[at(Opcode::PackF80Low)][at(Type::I64)] = &packF80Low;
        table[at(Opcode::PackF80High)][at(Type::I16)] = &packF80High;
    }
}
