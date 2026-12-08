#include "bil/HandlerTable.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

// The interpreter's float handlers: f32 and f64 as the host's float and double, which
// round to nearest, ties to even, as the host runs them by default.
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

        // Negation and absolute value change the sign bit alone, NaNs included.
        struct FNeg
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                using U = FloatBitType<F>;
                return std::bit_cast<F>(static_cast<U>(std::bit_cast<U>(value) ^ (U{ 1 } << (sizeof(F) * 8 - 1))));
            }
        };

        struct FAbs
        {
            template <typename F>
            static F apply(F value) noexcept
            {
                using U = FloatBitType<F>;
                return std::bit_cast<F>(static_cast<U>(std::bit_cast<U>(value) & ~(U{ 1 } << (sizeof(F) * 8 - 1))));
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
                const double value = getFloat<F>(frame, instruction->Operands[0]);
                const unsigned width = instruction->Auxiliary;
                const double limit = std::ldexp(1.0, static_cast<int>(width - 1));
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

        // To the result's type from the other.
        struct Convert
        {
            template <typename F>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                using From = std::conditional_t<std::is_same_v<F, float>, double, float>;
                putFloat<F>(frame, instruction->Result, static_cast<F>(getFloat<From>(frame, instruction->Operands[0])));
                return instruction + 1;
            }
        };

        // An 80-bit extended float from its significand, with its explicit integer bit, and
        // its sign and exponent.
        const Instruction* unpackF80(const Instruction* instruction, Frame& frame) noexcept
        {
            const std::uint64_t significand = frame.Values[instruction->Operands[0]].Low;
            const auto top = static_cast<std::uint16_t>(frame.Values[instruction->Operands[1]].Low);
            const bool negative = (top >> 15) != 0;
            const int exponent = top & 0x7FFF;
            double value;
            if (exponent == 0x7FFF)
            {
                const std::uint64_t fraction = significand << 1;
                if (fraction == 0)
                {
                    value = std::numeric_limits<double>::infinity();
                }
                else
                {
                    // A quiet NaN, keeping what of the payload fits.
                    value = std::bit_cast<double>(0x7FF8'0000'0000'0000ull | (fraction >> 12));
                }
            }
            else
            {
                // Exact but for the rounding of the significand to 53 bits.
                value = std::ldexp(static_cast<double>(significand), exponent - 16383 - 63);
            }
            putFloat<double>(frame, instruction->Result, negative ? -value : value);
            return instruction + 1;
        }

        struct Extended
        {
            std::uint64_t Significand;
            std::uint16_t Top;
        };

        Extended toExtended(double value) noexcept
        {
            const auto bits = std::bit_cast<std::uint64_t>(value);
            const auto sign = static_cast<std::uint16_t>((bits >> 63) << 15);
            const auto exponent = static_cast<std::int32_t>((bits >> 52) & 0x7FF);
            const std::uint64_t fraction = bits & ((std::uint64_t{ 1 } << 52) - 1);
            constexpr std::uint64_t Integer = std::uint64_t{ 1 } << 63;
            if (exponent == 0x7FF)
            {
                return { fraction == 0 ? Integer : (Integer | (fraction << 11)), static_cast<std::uint16_t>(sign | 0x7FFF) };
            }
            if (exponent == 0)
            {
                if (fraction == 0)
                {
                    return { 0, sign };
                }
                // A denormal double is a normal extended float.
                const int zeros = std::countl_zero(fraction);
                return { fraction << zeros, static_cast<std::uint16_t>(sign | (63 - 1074 - zeros + 16383)) };
            }
            return { Integer | (fraction << 11), static_cast<std::uint16_t>(sign | (exponent - 1023 + 16383)) };
        }

        const Instruction* packF80Low(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { toExtended(getFloat<double>(frame, instruction->Operands[0])).Significand, 0 };
            return instruction + 1;
        }

        const Instruction* packF80High(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { toExtended(getFloat<double>(frame, instruction->Operands[0])).Top, 0 };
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
        table[at(Opcode::FNeg)] = floatRow<Unary<FNeg>>();
        table[at(Opcode::FAbs)] = floatRow<Unary<FAbs>>();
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
        table[at(Opcode::UnpackF80)][at(Type::F64)] = &unpackF80;
        table[at(Opcode::PackF80Low)][at(Type::I64)] = &packF80Low;
        table[at(Opcode::PackF80High)][at(Type::I16)] = &packF80High;
    }
}
