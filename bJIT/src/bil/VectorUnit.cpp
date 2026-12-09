#include "bil/Estimate.hpp"
#include "bil/Float80.hpp"
#include "bil/HandlerTable.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

// The interpreter's v128 handlers, a lane at a time: lanes as arrays of their type, copied
// in and out of a value's cell.
namespace bjit::bil::handlers
{
    namespace
    {
        template <typename L>
        using LaneArray = std::array<L, 16 / sizeof(L)>;

        template <typename L>
        LaneArray<L> toLaneArray(const Cell& cell) noexcept
        {
            LaneArray<L> lanes;
            std::memcpy(lanes.data(), &cell, sizeof(Cell));
            return lanes;
        }

        template <typename L>
        Cell cellOf(const LaneArray<L>& lanes) noexcept
        {
            Cell cell;
            std::memcpy(static_cast<void*>(&cell), lanes.data(), sizeof(Cell));
            return cell;
        }

        template <typename L>
        using Signed = std::make_signed_t<L>;

        // Integer lanes wrap.
        struct VAdd
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                if constexpr (std::is_floating_point_v<L>)
                {
                    return left + right;
                }
                else
                {
                    return static_cast<L>(Promoted<L>(left) + Promoted<L>(right));
                }
            }
        };

        struct VSub
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                if constexpr (std::is_floating_point_v<L>)
                {
                    return left - right;
                }
                else
                {
                    return static_cast<L>(Promoted<L>(left) - Promoted<L>(right));
                }
            }
        };

        struct VMul
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                if constexpr (std::is_floating_point_v<L>)
                {
                    return left * right;
                }
                else
                {
                    return static_cast<L>(Promoted<L>(left) * Promoted<L>(right));
                }
            }
        };

        struct VDiv
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return left / right;
            }
        };

        struct VMin
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                if constexpr (std::is_floating_point_v<L>)
                {
                    return left < right ? left : right;
                }
                else
                {
                    return static_cast<Signed<L>>(left) < static_cast<Signed<L>>(right) ? left : right;
                }
            }
        };

        struct VMax
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                if constexpr (std::is_floating_point_v<L>)
                {
                    return left > right ? left : right;
                }
                else
                {
                    return static_cast<Signed<L>>(left) > static_cast<Signed<L>>(right) ? left : right;
                }
            }
        };

        struct VMinUnsigned
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return std::min(left, right);
            }
        };

        struct VMaxUnsigned
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return std::max(left, right);
            }
        };

        template <typename L>
        L saturateSigned(std::int64_t value) noexcept
        {
            using S = Signed<L>;
            return static_cast<L>(static_cast<S>(std::clamp<std::int64_t>(value, std::numeric_limits<S>::min(), std::numeric_limits<S>::max())));
        }

        template <typename L>
        L saturateUnsigned(std::int64_t value) noexcept
        {
            return static_cast<L>(std::clamp<std::int64_t>(value, 0, std::numeric_limits<L>::max()));
        }

        struct VAddSaturate
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return saturateSigned<L>(std::int64_t{ static_cast<Signed<L>>(left) } + static_cast<Signed<L>>(right));
            }
        };

        struct VAddSaturateUnsigned
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return saturateUnsigned<L>(std::int64_t{ left } + right);
            }
        };

        struct VSubSaturate
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return saturateSigned<L>(std::int64_t{ static_cast<Signed<L>>(left) } - static_cast<Signed<L>>(right));
            }
        };

        struct VSubSaturateUnsigned
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return saturateUnsigned<L>(std::int64_t{ left } - right);
            }
        };

        struct VMulHigh
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                const std::int64_t product = std::int64_t{ static_cast<Signed<L>>(left) } * static_cast<Signed<L>>(right);
                return static_cast<L>(static_cast<std::uint64_t>(product) >> (sizeof(L) * 8));
            }
        };

        struct VMulHighUnsigned
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return static_cast<L>((std::uint64_t{ left } * right) >> (sizeof(L) * 8));
            }
        };

        struct VAverageUnsigned
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return static_cast<L>((std::uint64_t{ left } + right + 1) >> 1);
            }
        };

        struct VCmpEqual
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return left == right ? static_cast<L>(~L{ 0 }) : L{ 0 };
            }
        };

        struct VCmpGreater
        {
            template <typename L>
            static L apply(L left, L right) noexcept
            {
                return static_cast<Signed<L>>(left) > static_cast<Signed<L>>(right) ? static_cast<L>(~L{ 0 }) : L{ 0 };
            }
        };

        struct VSqrt
        {
            template <typename L>
            static L apply(L value) noexcept
            {
                return std::sqrt(value);
            }
        };

        // Single lanes' as SSE's estimates, others' exact.
        struct VRecip
        {
            template <typename L>
            static L apply(L value) noexcept
            {
                if constexpr (std::is_same_v<L, float>)
                {
                    return std::bit_cast<float>(reciprocalEstimate(std::bit_cast<std::uint32_t>(value)));
                }
                else
                {
                    return L(1) / value;
                }
            }
        };

        struct VRSqrt
        {
            template <typename L>
            static L apply(L value) noexcept
            {
                if constexpr (std::is_same_v<L, float>)
                {
                    return std::bit_cast<float>(reciprocalSqrtEstimate(std::bit_cast<std::uint32_t>(value)));
                }
                else
                {
                    return L(1) / std::sqrt(value);
                }
            }
        };

        template <typename Operation>
        struct Lanewise
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const LaneArray<L> left = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                const LaneArray<L> right = toLaneArray<L>(frame.Values[instruction->Operands[1]]);
                LaneArray<L> result;
                for (std::size_t i = 0; i < result.size(); i++)
                {
                    result[i] = Operation::template apply<L>(left[i], right[i]);
                }
                frame.Values[instruction->Result] = cellOf<L>(result);
                return instruction + 1;
            }
        };

        template <typename Operation>
        struct LanewiseUnary
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const LaneArray<L> value = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                LaneArray<L> result;
                for (std::size_t i = 0; i < result.size(); i++)
                {
                    result[i] = Operation::template apply<L>(value[i]);
                }
                frame.Values[instruction->Result] = cellOf<L>(result);
                return instruction + 1;
            }
        };

        // Bitwise: the lanes do not matter.
        template <typename Operation>
        const Instruction* bitwise(const Instruction* instruction, Frame& frame) noexcept
        {
            const Cell left = frame.Values[instruction->Operands[0]];
            const Cell right = frame.Values[instruction->Operands[1]];
            frame.Values[instruction->Result] = { Operation::apply(left.Low, right.Low), Operation::apply(left.High, right.High) };
            return instruction + 1;
        }

        struct BitAnd
        {
            static std::uint64_t apply(std::uint64_t left, std::uint64_t right) noexcept
            {
                return left & right;
            }
        };

        struct BitOr
        {
            static std::uint64_t apply(std::uint64_t left, std::uint64_t right) noexcept
            {
                return left | right;
            }
        };

        struct BitXor
        {
            static std::uint64_t apply(std::uint64_t left, std::uint64_t right) noexcept
            {
                return left ^ right;
            }
        };

        struct BitAndNot
        {
            static std::uint64_t apply(std::uint64_t left, std::uint64_t right) noexcept
            {
                return ~left & right;
            }
        };

        const Instruction* floatCompare(const Instruction* instruction, Frame& frame) noexcept
        {
            const LaneArray<float> left = toLaneArray<float>(frame.Values[instruction->Operands[0]]);
            const LaneArray<float> right = toLaneArray<float>(frame.Values[instruction->Operands[1]]);
            LaneArray<std::uint32_t> result;
            for (std::size_t i = 0; i < result.size(); i++)
            {
                const float a = left[i];
                const float b = right[i];
                bool holds;
                switch (static_cast<FloatPredicate>(instruction->Immediate))
                {
                case FloatPredicate::Equal:
                    holds = a == b;
                    break;
                case FloatPredicate::Less:
                    holds = a < b;
                    break;
                case FloatPredicate::LessEqual:
                    holds = a <= b;
                    break;
                case FloatPredicate::Unordered:
                    holds = std::isnan(a) || std::isnan(b);
                    break;
                case FloatPredicate::NotEqual:
                    holds = !(a == b);
                    break;
                case FloatPredicate::NotLess:
                    holds = !(a < b);
                    break;
                case FloatPredicate::NotLessEqual:
                    holds = !(a <= b);
                    break;
                default:
                    holds = !std::isnan(a) && !std::isnan(b);
                    break;
                }
                result[i] = holds ? 0xFFFFFFFF : 0;
            }
            frame.Values[instruction->Result] = cellOf<std::uint32_t>(result);
            return instruction + 1;
        }

        // i16 pairs multiplied and summed into i32 lanes.
        const Instruction* mulAddPairs(const Instruction* instruction, Frame& frame) noexcept
        {
            const LaneArray<std::uint16_t> left = toLaneArray<std::uint16_t>(frame.Values[instruction->Operands[0]]);
            const LaneArray<std::uint16_t> right = toLaneArray<std::uint16_t>(frame.Values[instruction->Operands[1]]);
            LaneArray<std::uint32_t> result;
            for (std::size_t i = 0; i < result.size(); i++)
            {
                const std::int32_t low = std::int32_t{ static_cast<std::int16_t>(left[2 * i]) } * static_cast<std::int16_t>(right[2 * i]);
                const std::int32_t high = std::int32_t{ static_cast<std::int16_t>(left[2 * i + 1]) } * static_cast<std::int16_t>(right[2 * i + 1]);
                result[i] = static_cast<std::uint32_t>(low) + static_cast<std::uint32_t>(high);
            }
            frame.Values[instruction->Result] = cellOf<std::uint32_t>(result);
            return instruction + 1;
        }

        const Instruction* sumAbsoluteDifferences(const Instruction* instruction, Frame& frame) noexcept
        {
            const LaneArray<std::uint8_t> left = toLaneArray<std::uint8_t>(frame.Values[instruction->Operands[0]]);
            const LaneArray<std::uint8_t> right = toLaneArray<std::uint8_t>(frame.Values[instruction->Operands[1]]);
            std::uint64_t sums[2] = {};
            for (std::size_t i = 0; i < 16; i++)
            {
                sums[i / 8] += static_cast<std::uint64_t>(std::abs(int{ left[i] } - int{ right[i] }));
            }
            frame.Values[instruction->Result] = { sums[0], sums[1] };
            return instruction + 1;
        }

        // Lanes of L narrowed to half, operand 0's then operand 1's.
        template <typename L, bool Unsigned>
        const Instruction* pack(const Instruction* instruction, Frame& frame) noexcept
        {
            using Narrow = std::conditional_t<sizeof(L) == 2, std::uint8_t, std::uint16_t>;
            const LaneArray<L> left = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
            const LaneArray<L> right = toLaneArray<L>(frame.Values[instruction->Operands[1]]);
            LaneArray<Narrow> result;
            for (std::size_t i = 0; i < left.size(); i++)
            {
                const auto a = static_cast<Signed<L>>(left[i]);
                const auto b = static_cast<Signed<L>>(right[i]);
                result[i] = Unsigned ? saturateUnsigned<Narrow>(a) : saturateSigned<Narrow>(a);
                result[i + left.size()] = Unsigned ? saturateUnsigned<Narrow>(b) : saturateSigned<Narrow>(b);
            }
            frame.Values[instruction->Result] = cellOf<Narrow>(result);
            return instruction + 1;
        }

        template <bool High>
        struct Unpack
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const LaneArray<L> left = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                const LaneArray<L> right = toLaneArray<L>(frame.Values[instruction->Operands[1]]);
                constexpr std::size_t Half = 16 / sizeof(L) / 2;
                const std::size_t from = High ? Half : 0;
                LaneArray<L> result;
                for (std::size_t i = 0; i < Half; i++)
                {
                    result[2 * i] = left[from + i];
                    result[2 * i + 1] = right[from + i];
                }
                frame.Values[instruction->Result] = cellOf<L>(result);
                return instruction + 1;
            }
        };

        struct Shuffle
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                constexpr std::size_t Count = 16 / sizeof(L);
                const LaneArray<L> left = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                const LaneArray<L> right = toLaneArray<L>(frame.Values[instruction->Operands[1]]);
                LaneArray<L> result;
                for (std::size_t i = 0; i < Count; i++)
                {
                    const std::size_t from = (instruction->Immediate >> (4 * i)) & 15;
                    result[i] = from < Count ? left[from] : right[(from - Count) % Count];
                }
                frame.Values[instruction->Result] = cellOf<L>(result);
                return instruction + 1;
            }
        };

        const Instruction* intToFloat(const Instruction* instruction, Frame& frame) noexcept
        {
            const LaneArray<std::uint32_t> value = toLaneArray<std::uint32_t>(frame.Values[instruction->Operands[0]]);
            const auto mode = static_cast<Rounding>(get<std::uint32_t>(frame, instruction->Operands[1]) & 3);
            LaneArray<std::uint32_t> result;
            for (std::size_t i = 0; i < result.size(); i++)
            {
                result[i] = Float80::toFloat32(Float80::fromInteger(static_cast<std::int32_t>(value[i])), mode);
            }
            frame.Values[instruction->Result] = cellOf<std::uint32_t>(result);
            return instruction + 1;
        }

        const Instruction* floatToInt(const Instruction* instruction, Frame& frame) noexcept
        {
            const LaneArray<float> value = toLaneArray<float>(frame.Values[instruction->Operands[0]]);
            const std::uint32_t mode = get<std::uint32_t>(frame, instruction->Operands[1]) & 3;
            LaneArray<std::uint32_t> result;
            for (std::size_t i = 0; i < result.size(); i++)
            {
                double rounded = value[i];
                if (mode == 0)
                {
                    rounded = std::nearbyint(rounded);
                }
                else if (mode == 1)
                {
                    rounded = std::floor(rounded);
                }
                else if (mode == 2)
                {
                    rounded = std::ceil(rounded);
                }
                else
                {
                    rounded = std::trunc(rounded);
                }
                const bool fits = rounded >= -2147483648.0 && rounded < 2147483648.0;
                result[i] = fits ? static_cast<std::uint32_t>(static_cast<std::int32_t>(rounded)) : 0x80000000;
            }
            frame.Values[instruction->Result] = cellOf<std::uint32_t>(result);
            return instruction + 1;
        }

        template <int Kind>
        struct Shift
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const LaneArray<L> value = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                const std::uint64_t count = frame.Values[instruction->Operands[1]].Low;
                constexpr unsigned Width = sizeof(L) * 8;
                LaneArray<L> result;
                for (std::size_t i = 0; i < result.size(); i++)
                {
                    if constexpr (Kind == 0)
                    {
                        result[i] = count >= Width ? L{ 0 } : static_cast<L>(Promoted<L>(value[i]) << count);
                    }
                    else if constexpr (Kind == 1)
                    {
                        result[i] = count >= Width ? L{ 0 } : static_cast<L>(value[i] >> count);
                    }
                    else
                    {
                        result[i] = static_cast<L>(static_cast<Signed<L>>(value[i]) >> std::min<std::uint64_t>(count, Width - 1));
                    }
                }
                frame.Values[instruction->Result] = cellOf<L>(result);
                return instruction + 1;
            }
        };

        struct ExtractLane
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const LaneArray<L> value = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                const L lane = value[instruction->Immediate];
                using BitType = std::conditional_t<std::is_floating_point_v<L>, FloatBitType<L>, L>;
                frame.Values[instruction->Result] = { std::bit_cast<BitType>(lane), 0 };
                return instruction + 1;
            }
        };

        struct InsertLane
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                LaneArray<L> value = toLaneArray<L>(frame.Values[instruction->Operands[0]]);
                using BitType = std::conditional_t<std::is_floating_point_v<L>, FloatBitType<L>, L>;
                value[instruction->Immediate] = std::bit_cast<L>(static_cast<BitType>(frame.Values[instruction->Operands[1]].Low));
                frame.Values[instruction->Result] = cellOf<L>(value);
                return instruction + 1;
            }
        };

        struct SignMask
        {
            template <typename L>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                using BitType = std::conditional_t<std::is_floating_point_v<L>, FloatBitType<L>, L>;
                const LaneArray<BitType> value = toLaneArray<BitType>(frame.Values[instruction->Operands[0]]);
                std::uint64_t mask = 0;
                for (std::size_t i = 0; i < value.size(); i++)
                {
                    mask |= std::uint64_t{ topBit(value[i]) } << i;
                }
                frame.Values[instruction->Result] = { mask, 0 };
                return instruction + 1;
            }
        };

        // A handler for each of the integer lanes.
        template <typename Form>
        LaneRow integerRow() noexcept
        {
            LaneRow table{};
            table[at(LaneFormat::I8x16)] = &Form::template run<std::uint8_t>;
            table[at(LaneFormat::I16x8)] = &Form::template run<std::uint16_t>;
            table[at(LaneFormat::I32x4)] = &Form::template run<std::uint32_t>;
            table[at(LaneFormat::I64x2)] = &Form::template run<std::uint64_t>;
            return table;
        }

        // A handler for the i8 and i16 lanes only, which alone saturate on the i386.
        template <typename Form>
        LaneRow narrowRow() noexcept
        {
            LaneRow table{};
            table[at(LaneFormat::I8x16)] = &Form::template run<std::uint8_t>;
            table[at(LaneFormat::I16x8)] = &Form::template run<std::uint16_t>;
            return table;
        }

        template <typename Form>
        LaneRow fullRow() noexcept
        {
            LaneRow table = integerRow<Form>();
            table[at(LaneFormat::F32x4)] = &Form::template run<float>;
            return table;
        }

        template <typename Form>
        LaneRow floatRow() noexcept
        {
            LaneRow table{};
            table[at(LaneFormat::F32x4)] = &Form::template run<float>;
            return table;
        }

        LaneRow every(Handler handler) noexcept
        {
            LaneRow table{};
            table.fill(handler);
            return table;
        }

        LaneTable makeTable() noexcept
        {
            LaneTable table{};
            table[at(Opcode::VAdd)] = fullRow<Lanewise<VAdd>>();
            table[at(Opcode::VSub)] = fullRow<Lanewise<VSub>>();
            table[at(Opcode::VMul)] = fullRow<Lanewise<VMul>>();
            table[at(Opcode::VDiv)] = floatRow<Lanewise<VDiv>>();
            table[at(Opcode::VMin)] = fullRow<Lanewise<VMin>>();
            table[at(Opcode::VMax)] = fullRow<Lanewise<VMax>>();
            table[at(Opcode::VMinUnsigned)] = integerRow<Lanewise<VMinUnsigned>>();
            table[at(Opcode::VMaxUnsigned)] = integerRow<Lanewise<VMaxUnsigned>>();
            table[at(Opcode::VAddSaturate)] = narrowRow<Lanewise<VAddSaturate>>();
            table[at(Opcode::VAddSaturateUnsigned)] = narrowRow<Lanewise<VAddSaturateUnsigned>>();
            table[at(Opcode::VSubSaturate)] = narrowRow<Lanewise<VSubSaturate>>();
            table[at(Opcode::VSubSaturateUnsigned)] = narrowRow<Lanewise<VSubSaturateUnsigned>>();
            table[at(Opcode::VMulHigh)][at(LaneFormat::I16x8)] = &Lanewise<VMulHigh>::run<std::uint16_t>;
            table[at(Opcode::VMulHighUnsigned)][at(LaneFormat::I16x8)] = &Lanewise<VMulHighUnsigned>::run<std::uint16_t>;
            table[at(Opcode::VAverageUnsigned)] = narrowRow<Lanewise<VAverageUnsigned>>();
            table[at(Opcode::VMulAddPairs)][at(LaneFormat::I16x8)] = &mulAddPairs;
            table[at(Opcode::VSumAbsoluteDifferences)][at(LaneFormat::I8x16)] = &sumAbsoluteDifferences;
            table[at(Opcode::VAnd)] = every(&bitwise<BitAnd>);
            table[at(Opcode::VOr)] = every(&bitwise<BitOr>);
            table[at(Opcode::VXor)] = every(&bitwise<BitXor>);
            table[at(Opcode::VAndNot)] = every(&bitwise<BitAndNot>);
            table[at(Opcode::VCmpEqual)] = integerRow<Lanewise<VCmpEqual>>();
            table[at(Opcode::VCmpGreater)] = integerRow<Lanewise<VCmpGreater>>();
            table[at(Opcode::VFCmp)][at(LaneFormat::F32x4)] = &floatCompare;
            // Packs by the lanes they narrow.
            table[at(Opcode::VPackSigned)][at(LaneFormat::I16x8)] = &pack<std::uint16_t, false>;
            table[at(Opcode::VPackSigned)][at(LaneFormat::I32x4)] = &pack<std::uint32_t, false>;
            table[at(Opcode::VPackUnsigned)][at(LaneFormat::I16x8)] = &pack<std::uint16_t, true>;
            table[at(Opcode::VPackUnsigned)][at(LaneFormat::I32x4)] = &pack<std::uint32_t, true>;
            table[at(Opcode::VUnpackLow)] = integerRow<Unpack<false>>();
            table[at(Opcode::VUnpackLow)][at(LaneFormat::F32x4)] = &Unpack<false>::run<std::uint32_t>;
            table[at(Opcode::VUnpackHigh)] = integerRow<Unpack<true>>();
            table[at(Opcode::VUnpackHigh)][at(LaneFormat::F32x4)] = &Unpack<true>::run<std::uint32_t>;
            table[at(Opcode::VShuffle)][at(LaneFormat::I16x8)] = &Shuffle::run<std::uint16_t>;
            table[at(Opcode::VShuffle)][at(LaneFormat::I32x4)] = &Shuffle::run<std::uint32_t>;
            table[at(Opcode::VShuffle)][at(LaneFormat::F32x4)] = &Shuffle::run<std::uint32_t>;
            table[at(Opcode::VShuffle)][at(LaneFormat::I64x2)] = &Shuffle::run<std::uint64_t>;
            table[at(Opcode::VSqrt)] = floatRow<LanewiseUnary<VSqrt>>();
            table[at(Opcode::VRecip)] = floatRow<LanewiseUnary<VRecip>>();
            table[at(Opcode::VRSqrt)] = floatRow<LanewiseUnary<VRSqrt>>();
            table[at(Opcode::VIntToFloat)] = every(&intToFloat);
            table[at(Opcode::VFloatToInt)] = every(&floatToInt);
            table[at(Opcode::VShiftLeft)] = integerRow<Shift<0>>();
            table[at(Opcode::VShiftRight)] = integerRow<Shift<1>>();
            table[at(Opcode::VShiftRightArithmetic)] = integerRow<Shift<2>>();
            table[at(Opcode::ExtractLane)] = fullRow<ExtractLane>();
            table[at(Opcode::InsertLane)] = fullRow<InsertLane>();
            table[at(Opcode::SignMask)] = fullRow<SignMask>();
            return table;
        }
    }

    const LaneTable& vectorUnit()
    {
        static const LaneTable s_Table = makeTable();
        return s_Table;
    }
}
