#include "lower/Expansion.hpp"

#include "bil/Builder.hpp"
#include "bil/Flags.hpp"
#include "lower/Host.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        // An expansion: appends to out what computes operation's value, of operands, the
        // operation's own as the copy has them, and returns that value; for an operation of
        // no value, any of those it appended. Each is written from the definition it
        // expands, and leaves clear what the definition leaves unspecified.
        using Expander = bil::Value (*)(bil::Builder& out, const bil::Operation& operation, std::span<const bil::Value> operands);

        using bil::Builder;
        using bil::Flag;
        using bil::FlagsKind;
        using bil::Opcode;
        using bil::Type;
        using bil::Value;

        // The i32 bit at flag's place in the flags.
        Value placed(Builder& b, Value bit, Flag flag)
        {
            const auto shift = static_cast<std::uint32_t>(flag);
            return shift == 0 ? bit : b.binary(Opcode::ShiftLeft, bit, b.constant(Type::I32, shift));
        }

        Value widened(Builder& b, Value set)
        {
            return b.convert(Opcode::ZeroExtend, Type::I32, set);
        }

        // Bit at of value, as an i32.
        Value bitOf(Builder& b, Value value, std::uint32_t at)
        {
            return b.extract(Type::I32, value, at, 1);
        }

        Value either(Builder& b, std::initializer_list<Value> bits)
        {
            Value all = *bits.begin();
            for (auto bit = bits.begin() + 1; bit != bits.end(); ++bit)
            {
                all = b.binary(Opcode::Or, all, *bit);
            }
            return all;
        }

        // The result flags of r, an N-bit result: ZF where it is zero, SF its bit N-1, PF
        // where its low byte has an even number of ones.
        Value resultFlags(Builder& b, Value r, Type type)
        {
            const std::uint32_t width = bil::bitWidth(type);
            const Value zero = widened(b, b.compare(Opcode::Equal, r, b.constant(type, 0)));
            const Value ones = b.unary(Opcode::PopCount, b.extract(Type::I32, r, 0, 8));
            const Value even = b.binary(Opcode::Xor, b.binary(Opcode::And, ones, b.constant(Type::I32, 1)), b.constant(Type::I32, 1));
            return either(b, { placed(b, zero, Flag::ZF), placed(b, bitOf(b, r, width - 1), Flag::SF), placed(b, even, Flag::PF) });
        }

        // AF of an addition or subtraction of left and right that leaves r: the carry or
        // borrow out of bit 3.
        Value adjustFlag(Builder& b, Value left, Value right, Value r)
        {
            return placed(b, bitOf(b, b.binary(Opcode::Xor, b.binary(Opcode::Xor, left, right), r), 4), Flag::AF);
        }

        // The bits of flags before, of mask.
        Value kept(Builder& b, Value before, std::uint32_t mask)
        {
            return b.binary(Opcode::And, b.emit(Opcode::FlagsBits, Type::I32, { before }), b.constant(Type::I32, mask));
        }

        // a + b + carry, or a - b - carry: the flags, all computed.
        Value arithmetic(Builder& b, bool subtracting, Value left, Value right, Value carry, Type type)
        {
            const Value extra = b.convert(Opcode::ZeroExtend, type, carry);
            const Opcode combine = subtracting ? Opcode::Sub : Opcode::Add;
            const Value r = b.binary(combine, b.binary(combine, left, right), extra);
            const Value out = b.flag(subtracting ? Opcode::SubBorrow : Opcode::AddCarry, left, right, carry);
            const Value overflow = b.flag(subtracting ? Opcode::SubOverflow : Opcode::AddOverflow, left, right, carry);
            return either(b, { widened(b, out), placed(b, widened(b, overflow), Flag::OF), adjustFlag(b, left, right, r), resultFlags(b, r, type) });
        }

        Value flagsFrom(Builder& b, Value bits)
        {
            return b.emit(Opcode::FlagsFrom, Type::Flags, { bits });
        }

        // A shift's or rotate's count masked as the i386 masks it, where it is a constant.
        std::optional<std::uint64_t> knownCount(const Builder& b, Value count) noexcept
        {
            const bil::Operation& given = b.block().Operations[count.Index];
            return given.Code == Opcode::Const ? std::optional(given.Immediate & 31) : std::nullopt;
        }

        // flagsof, by its kind's definition in bil/Flags.hpp. The flags it leaves
        // unspecified are clear, as bil::UnspecifiedFlags::Clear has them.
        Value expandFlags(Builder& b, const bil::Operation& operation, std::span<const Value> operands)
        {
            const FlagsKind kind = bil::kindOf(operation.Auxiliary);
            const Type type = bil::widthOf(operation.Auxiliary);
            const std::uint32_t width = bil::bitWidth(type);
            const bil::FlagsDefinition& definition = bil::definitionOf(kind);
            const Value a = operands[0];
            const Value before = definition.TakesFlags ? operands[definition.DataOperands] : Value{};
            const Value noCarry = b.constant(Type::I1, 0);
            constexpr std::uint32_t Carry = bil::bitOf(Flag::CF);
            switch (kind)
            {
            case FlagsKind::Add:
                return flagsFrom(b, arithmetic(b, false, a, operands[1], noCarry, type));
            case FlagsKind::Sub:
                return flagsFrom(b, arithmetic(b, true, a, operands[1], noCarry, type));
            case FlagsKind::AddWithCarry:
                return flagsFrom(b, arithmetic(b, false, a, operands[1], b.flagBit(before, Flag::CF), type));
            case FlagsKind::SubWithBorrow:
                return flagsFrom(b, arithmetic(b, true, a, operands[1], b.flagBit(before, Flag::CF), type));
            case FlagsKind::Increment:
            case FlagsKind::Decrement: {
                const Value all = arithmetic(b, kind == FlagsKind::Decrement, a, b.constant(type, 1), noCarry, type);
                return flagsFrom(b, b.binary(Opcode::Or, b.binary(Opcode::And, all, b.constant(Type::I32, ~Carry)), kept(b, before, Carry)));
            }
            case FlagsKind::Negate:
                return flagsFrom(b, arithmetic(b, true, b.constant(type, 0), a, noCarry, type));
            case FlagsKind::Logic:
                return flagsFrom(b, resultFlags(b, a, type));
            case FlagsKind::ShiftLeft:
            case FlagsKind::ShiftRight:
            case FlagsKind::ShiftRightArithmetic: {
                // A constant count is known here: none keeps the flags, and any other needs
                // no choice of them.
                const std::optional<std::uint64_t> known = knownCount(b, operands[1]);
                if (known == 0)
                {
                    return before;
                }
                // In 64 bits, where no masked count shifts every bit out.
                const Value count = known ? b.constant(type, *known) : b.binary(Opcode::And, operands[1], b.constant(type, 31));
                const Value wideCount = b.convert(Opcode::ZeroExtend, Type::I64, count);
                const Value lastCount = b.binary(Opcode::Sub, wideCount, b.constant(Type::I64, 1));
                Value r{};
                Value out{};
                Value overflow{};
                if (kind == FlagsKind::ShiftLeft)
                {
                    const Value shifted = b.binary(Opcode::ShiftLeft, b.convert(Opcode::ZeroExtend, Type::I64, a), wideCount);
                    r = b.convert(Opcode::Truncate, type, shifted);
                    out = bitOf(b, shifted, width);
                    overflow = b.binary(Opcode::Xor, out, bitOf(b, r, width - 1));
                }
                else if (kind == FlagsKind::ShiftRight)
                {
                    const Value wide = b.convert(Opcode::ZeroExtend, Type::I64, a);
                    r = b.convert(Opcode::Truncate, type, b.binary(Opcode::ShiftRight, wide, wideCount));
                    out = bitOf(b, b.binary(Opcode::ShiftRight, wide, lastCount), 0);
                    overflow = bitOf(b, a, width - 1);
                }
                else
                {
                    const Value wide = b.convert(Opcode::SignExtend, Type::I64, a);
                    r = b.convert(Opcode::Truncate, type, b.binary(Opcode::ShiftRightArithmetic, wide, wideCount));
                    out = bitOf(b, b.binary(Opcode::ShiftRightArithmetic, wide, lastCount), 0);
                    overflow = b.constant(Type::I32, 0);
                }
                // CF where the count is less than N, or for SAR any; OF where it is 1.
                const Value carried = kind == FlagsKind::ShiftRightArithmetic ? out : b.binary(Opcode::And, out, widened(b, b.compare(Opcode::LessUnsigned, count, b.constant(type, width))));
                const Value once = b.binary(Opcode::And, overflow, widened(b, b.compare(Opcode::Equal, count, b.constant(type, 1))));
                const Value shiftedFlags = flagsFrom(b, either(b, { carried, placed(b, once, Flag::OF), resultFlags(b, r, type) }));
                return known ? shiftedFlags : b.select(b.compare(Opcode::Equal, count, b.constant(type, 0)), before, shiftedFlags);
            }
            case FlagsKind::RotateLeft:
            case FlagsKind::RotateRight: {
                const std::optional<std::uint64_t> known = knownCount(b, operands[1]);
                if (known == 0)
                {
                    return before;
                }
                const Value count = known ? b.constant(type, *known) : b.binary(Opcode::And, operands[1], b.constant(type, 31));
                const bool left = kind == FlagsKind::RotateLeft;
                const Value r = b.binary(left ? Opcode::RotateLeft : Opcode::RotateRight, a, count);
                const Value high = bitOf(b, r, width - 1);
                const Value out = left ? bitOf(b, r, 0) : high;
                const Value overflow = b.binary(Opcode::Xor, left ? out : high, left ? high : bitOf(b, r, width - 2));
                constexpr std::uint32_t Others = bil::bitOf(Flag::PF) | bil::bitOf(Flag::AF) | bil::bitOf(Flag::ZF) | bil::bitOf(Flag::SF);
                // OF where the count is 1.
                const Value once = b.binary(Opcode::And, overflow, widened(b, b.compare(Opcode::Equal, count, b.constant(type, 1))));
                const Value rotated = flagsFrom(b, either(b, { out, placed(b, once, Flag::OF), kept(b, before, Others) }));
                return known ? rotated : b.select(b.compare(Opcode::Equal, count, b.constant(type, 0)), before, rotated);
            }
            case FlagsKind::MultiplyUnsigned:
            case FlagsKind::MultiplySigned: {
                const Value right = operands[1];
                Value wide{};
                if (kind == FlagsKind::MultiplyUnsigned)
                {
                    wide = b.compare(Opcode::NotEqual, b.binary(Opcode::MulHighUnsigned, a, right), b.constant(type, 0));
                }
                else
                {
                    const Value low = b.binary(Opcode::Mul, a, right);
                    const Value sign = b.binary(Opcode::ShiftRightArithmetic, low, b.constant(type, width - 1));
                    wide = b.compare(Opcode::NotEqual, b.binary(Opcode::MulHighSigned, a, right), sign);
                }
                const Value set = widened(b, wide);
                return flagsFrom(b, b.binary(Opcode::Or, set, placed(b, set, Flag::OF)));
            }
            case FlagsKind::BitScan:
                return flagsFrom(b, placed(b, widened(b, b.compare(Opcode::Equal, a, b.constant(type, 0))), Flag::ZF));
            case FlagsKind::BitTest: {
                const Value tested = bitOf(b, b.binary(Opcode::ShiftRight, a, operands[1]), 0);
                return flagsFrom(b, b.binary(Opcode::Or, tested, kept(b, before, bil::bitOf(Flag::ZF))));
            }
            case FlagsKind::FloatCompare: {
                const Value unordered = b.compare(Opcode::FCmpUnordered, a, operands[1]);
                const Value zero = b.binary(Opcode::Or, b.compare(Opcode::FCmpEqual, a, operands[1]), unordered);
                const Value carry = b.binary(Opcode::Or, b.compare(Opcode::FCmpLess, a, operands[1]), unordered);
                return flagsFrom(b, either(b, { widened(b, carry), placed(b, widened(b, unordered), Flag::PF), placed(b, widened(b, zero), Flag::ZF) }));
            }
            default:
                return {};
            }
        }

        // FRoundPrecision, see Opcode: where the control word's PC, its bits 8 and 9, is
        // 00, the f64's bits with the significand's low 29 rounded off, to nearest and to
        // even, as an integer's; the f64 itself otherwise.
        Value expandPrecision(Builder& b, const bil::Operation&, std::span<const Value> operands)
        {
            constexpr std::uint64_t Dropped = (std::uint64_t{ 1 } << 29) - 1;
            const Value bits = b.emit(Opcode::Bitcast, Type::I64, { operands[0] });
            const Value single = b.compare(Opcode::Equal, b.extract(Type::I32, operands[1], 8, 2), b.constant(Type::I32, 0));
            const Value odd = b.binary(Opcode::And, b.binary(Opcode::ShiftRight, bits, b.constant(Type::I64, 29)), b.constant(Type::I64, 1));
            const Value biased = b.binary(Opcode::Add, b.binary(Opcode::Add, bits, b.constant(Type::I64, Dropped >> 1)), odd);
            const Value rounded = b.binary(Opcode::And, biased, b.constant(Type::I64, ~Dropped));
            return b.emit(Opcode::Bitcast, Type::F64, { b.select(single, rounded, bits) });
        }

        // The f80s, docs/x87.md: the guest's 80-bit format is memory's alone, made of the
        // bits an f32 or an f64 has and made into them, and no host computes in it. A
        // conversion out of an unpackf80, and the packs of a conversion into an f80, are
        // the integer operations on those bits that Float80's toBinary and fromBinary are,
        // and the f80 between them is never made.

        // An IEEE binary format, by its fraction's and exponent's bits.
        struct BinaryFormat
        {
            std::uint32_t FractionBits;
            std::uint32_t ExponentBits;
            Type Bits;
            Type Float;
        };

        constexpr std::uint64_t IntegerBit = std::uint64_t{ 1 } << 63;
        constexpr std::uint64_t QuietBit = std::uint64_t{ 1 } << 62;
        constexpr std::uint64_t ExtendedBias = 16383;
        constexpr std::uint64_t ExtendedMaxExponent = 0x7FFF;

        std::optional<BinaryFormat> binaryFormatOf(Type type) noexcept
        {
            switch (type)
            {
            case Type::F32:
                return BinaryFormat{ .FractionBits = 23, .ExponentBits = 8, .Bits = Type::I32, .Float = Type::F32 };
            case Type::F64:
                return BinaryFormat{ .FractionBits = 52, .ExponentBits = 11, .Bits = Type::I64, .Float = Type::F64 };
            default:
                return std::nullopt;
            }
        }

        // The rounding control of a conversion's environment, the control word, where it
        // is a constant of code's.
        std::optional<std::uint32_t> roundingOf(const bil::Block& code, std::uint32_t environment) noexcept
        {
            const bil::Operation& given = code.Operations[environment];
            if (given.Code != Opcode::Const)
            {
                return std::nullopt;
            }
            return static_cast<std::uint32_t>((given.Immediate >> 10) & 3);
        }

        Value constant64(Builder& b, std::uint64_t value)
        {
            return b.constant(Type::I64, value);
        }

        // The f32 or f64 nearest the f80 of significand and top, rounded as rounding, the
        // control word's RC, says, as Float80::toFloat64 and toFloat32 give it.
        Value fromExtended(Builder& b, BinaryFormat format, Value significand, Value top, std::uint32_t rounding)
        {
            const std::uint32_t f = format.FractionBits;
            const std::uint64_t formatBias = (std::uint64_t{ 1 } << (format.ExponentBits - 1)) - 1;
            const std::uint64_t formatMax = (std::uint64_t{ 1 } << format.ExponentBits) - 1;
            const std::uint64_t fractionMask = (std::uint64_t{ 1 } << f) - 1;
            const std::uint64_t dropped = 63 - f;
            const auto i64 = [&](std::uint64_t value)
            {
                return constant64(b, value);
            };
            const auto bit = [&](Value condition)
            {
                return b.convert(Opcode::ZeroExtend, Type::I64, condition);
            };
            const Value word = b.convert(Opcode::ZeroExtend, Type::I64, top);
            const Value exponent = b.binary(Opcode::And, word, i64(ExtendedMaxExponent));
            const Value negative = b.binary(Opcode::And, b.binary(Opcode::ShiftRight, word, i64(15)), i64(1));
            const Value negativeSet = b.compare(Opcode::NotEqual, negative, i64(0));
            const Value sign = b.binary(Opcode::ShiftLeft, negative, i64(f + format.ExponentBits));
            const Value maxed = b.binary(Opcode::ShiftLeft, i64(formatMax), i64(f));

            // A finite value: a denormal's significand normalized, its exponent the least
            // normal one's less the shift.
            const Value denormal = b.compare(Opcode::Equal, exponent, i64(0));
            const Value shift = b.select(denormal, b.unary(Opcode::LeadingZeros, significand), i64(0));
            const Value normalized = b.binary(Opcode::ShiftLeft, significand, shift);
            const Value effective = b.binary(Opcode::Sub, b.select(denormal, i64(1), exponent), shift);
            const Value biased = b.binary(Opcode::Sub, effective, i64(ExtendedBias - formatBias));
            const Value below = b.compare(Opcode::LessSigned, biased, i64(1));
            // The bits dropped below the kept ones: past 64 of them, none is kept, and the
            // value is one of the least denormal or zero.
            const Value dropping = b.select(below, b.binary(Opcode::Sub, i64(dropped + 1), biased), i64(dropped));
            const Value beyond = b.compare(Opcode::LessUnsigned, i64(64), dropping);
            const Value count = b.select(beyond, i64(64), dropping);
            const Value whole = b.compare(Opcode::Equal, count, i64(64));
            const Value kept = b.select(whole, i64(0), b.binary(Opcode::ShiftRight, normalized, count));
            const Value rest = b.binary(Opcode::ShiftLeft, normalized, b.binary(Opcode::Sub, i64(64), count));
            const Value inexact = b.compare(Opcode::NotEqual, rest, i64(0));
            const Value nonzero = b.compare(Opcode::NotEqual, normalized, i64(0));
            Value up{};
            Value least{};
            Value overflowed{};
            const Value greatest = i64(((formatMax - 1) << f) | fractionMask);
            switch (rounding)
            {
            case 0: {
                const Value above = b.compare(Opcode::LessUnsigned, i64(IntegerBit), rest);
                const Value tie = b.compare(Opcode::Equal, rest, i64(IntegerBit));
                const Value odd = b.compare(Opcode::NotEqual, b.binary(Opcode::And, kept, i64(1)), i64(0));
                up = bit(b.binary(Opcode::Or, above, b.binary(Opcode::And, tie, odd)));
                least = i64(0);
                overflowed = maxed;
                break;
            }
            case 1:
                up = b.binary(Opcode::And, negative, bit(inexact));
                least = b.binary(Opcode::And, negative, bit(nonzero));
                overflowed = b.select(negativeSet, maxed, greatest);
                break;
            case 2:
                up = b.binary(Opcode::And, b.binary(Opcode::Xor, negative, i64(1)), bit(inexact));
                least = b.binary(Opcode::And, b.binary(Opcode::Xor, negative, i64(1)), bit(nonzero));
                overflowed = b.select(negativeSet, greatest, maxed);
                break;
            default:
                up = i64(0);
                least = i64(0);
                overflowed = greatest;
                break;
            }
            const Value rounded = b.binary(Opcode::Add, kept, up);
            const Value field = b.select(below, i64(0), biased);
            // The kept bits carry the integer bit to the exponent's field, which then
            // holds the exponent less one; a carry out of a denormal goes on into it too.
            const Value packed = b.select(b.compare(Opcode::Equal, field, i64(0)), rounded, b.binary(Opcode::Add, b.binary(Opcode::ShiftLeft, b.binary(Opcode::Sub, field, i64(1)), i64(f)), rounded));
            const Value overflow = b.binary(Opcode::Or, b.compare(Opcode::LessEqualSigned, i64(formatMax), biased), b.compare(Opcode::LessEqualUnsigned, maxed, packed));
            const Value finite = b.select(beyond, least, b.select(overflow, overflowed, packed));

            // An infinity and a NaN, quiet, its payload's top bits kept.
            const Value payload = b.binary(Opcode::ShiftLeft, significand, i64(1));
            const Value fraction = b.binary(Opcode::ShiftRight, payload, i64(64 - f));
            const Value quiet = b.select(b.compare(Opcode::NotEqual, payload, i64(0)), i64(std::uint64_t{ 1 } << (f - 1)), i64(0));
            const Value special = b.binary(Opcode::Or, b.binary(Opcode::Or, maxed, fraction), quiet);
            // An exponent with no integer bit, which the i387 refuses: the indefinite NaN.
            const Value unnormal = b.compare(Opcode::Equal, b.binary(Opcode::And, significand, i64(IntegerBit)), i64(0));
            const Value refused = b.binary(Opcode::And, b.compare(Opcode::NotEqual, exponent, i64(0)), unnormal);
            const std::uint64_t indefinite = (std::uint64_t{ 1 } << (f + format.ExponentBits)) | (formatMax << f) | (std::uint64_t{ 1 } << (f - 1));
            const Value magnitude = b.select(b.compare(Opcode::Equal, exponent, i64(ExtendedMaxExponent)), special, finite);
            Value bits = b.select(refused, i64(indefinite), b.binary(Opcode::Or, sign, magnitude));
            if (format.Bits != Type::I64)
            {
                bits = b.convert(Opcode::Truncate, format.Bits, bits);
            }
            return b.emit(Opcode::Bitcast, format.Float, { bits });
        }

        // An f80's bits: its significand, and its sign and exponent above it.
        struct ExtendedBits
        {
            Value Significand;
            Value Top;
        };

        // The f80 an f32 or an f64 is, exactly, as Float80::fromFloat64 and fromFloat32 make
        // it.
        ExtendedBits toExtended(Builder& b, BinaryFormat format, Value value)
        {
            const std::uint32_t f = format.FractionBits;
            const std::uint64_t formatBias = (std::uint64_t{ 1 } << (format.ExponentBits - 1)) - 1;
            const std::uint64_t formatMax = (std::uint64_t{ 1 } << format.ExponentBits) - 1;
            const auto i64 = [&](std::uint64_t constant)
            {
                return constant64(b, constant);
            };
            Value bits = b.emit(Opcode::Bitcast, format.Bits, { value });
            if (format.Bits != Type::I64)
            {
                bits = b.convert(Opcode::ZeroExtend, Type::I64, bits);
            }
            const Value exponent = b.binary(Opcode::And, b.binary(Opcode::ShiftRight, bits, i64(f)), i64(formatMax));
            const Value fraction = b.binary(Opcode::And, bits, i64((std::uint64_t{ 1 } << f) - 1));
            const Value maxed = b.compare(Opcode::Equal, exponent, i64(formatMax));
            const Value least = b.compare(Opcode::Equal, exponent, i64(0));
            const Value none = b.compare(Opcode::Equal, fraction, i64(0));
            const Value zeros = b.unary(Opcode::LeadingZeros, fraction);
            // A signaling NaN is made quiet, as loading it does with the exception masked.
            const Value integer = b.binary(Opcode::Or, i64(IntegerBit), b.binary(Opcode::ShiftLeft, fraction, i64(63 - f)));
            const Value special = b.select(none, i64(IntegerBit), b.binary(Opcode::Or, integer, i64(QuietBit)));
            const Value significand = b.select(maxed, special, b.select(least, b.binary(Opcode::ShiftLeft, fraction, zeros), integer));
            const Value sign = b.binary(Opcode::ShiftLeft, b.binary(Opcode::ShiftRight, bits, i64(f + format.ExponentBits)), i64(15));
            const Value normal = b.binary(Opcode::Add, exponent, i64(ExtendedBias - formatBias));
            // A denormal's: its fraction's top bit moved to bit 63.
            const Value denormal = b.select(none, i64(0), b.binary(Opcode::Sub, i64(64 - formatBias - f + ExtendedBias), zeros));
            const Value field = b.select(maxed, i64(ExtendedMaxExponent), b.select(least, denormal, normal));
            return { .Significand = significand, .Top = b.convert(Opcode::Truncate, Type::I16, b.binary(Opcode::Or, sign, field)) };
        }

        // Which of code's f80s are never made: an unpackf80 each user of which converts
        // it, as its operand 0, to an f32 or an f64 by a constant control word, and a
        // conversion of an f32 or an f64 to an f80 each user of which packs it.
        // The f80s never made: each one unpacked from memory's bits or converted from an
        // f32 or f64, every use of which packs its bits or converts it to an f32 or f64 by
        // a constant environment. Such an f80 is its bits alone, in integer values. Magnum
        // folds an f80 packed and unpacked again into the f80, so a conversion may meet
        // either.
        std::vector<bool> unmadeExtended(const bil::Block& code)
        {
            const std::size_t count = code.Operations.size();
            std::vector<bool> candidate(count, false);
            for (std::uint32_t index = 0; index < count; index++)
            {
                const bil::Operation& operation = code.Operations[index];
                candidate[index] = operation.Code == Opcode::UnpackF80 || (operation.Code == Opcode::FConvert && operation.DataType == Type::F80 && binaryFormatOf(code.Operations[operation.Operands[0]].DataType));
            }
            std::vector<bool> refused(count, false);
            std::vector<bool> used(count, false);
            for (std::uint32_t index = 0; index < count; index++)
            {
                const bil::Operation& operation = code.Operations[index];
                const std::uint32_t operands = bil::operandCount(operation);
                for (std::uint32_t i = 0; i < operands; i++)
                {
                    const std::uint32_t value = operation.Operands[i];
                    if (!candidate[value])
                    {
                        continue;
                    }
                    used[value] = true;
                    const bool packs = operation.Code == Opcode::PackF80Low || operation.Code == Opcode::PackF80High;
                    const bool converts = operation.Code == Opcode::FConvert && binaryFormatOf(operation.DataType) && roundingOf(code, operation.Operands[1]);
                    refused[value] = refused[value] || i != 0 || !(packs || converts);
                }
            }
            std::vector<bool> unmade(count, false);
            for (std::uint32_t index = 0; index < count; index++)
            {
                unmade[index] = candidate[index] && used[index] && !refused[index];
            }
            return unmade;
        }

        Expander expanderOf(const bil::Operation& operation) noexcept
        {
            if (operation.Code == Opcode::FlagsOf && bil::kindOf(operation.Auxiliary) < FlagsKind::Count)
            {
                return &expandFlags;
            }
            if (operation.Code == Opcode::FRoundPrecision)
            {
                return &expandPrecision;
            }
            return nullptr;
        }
    }

    bool expandable(const bil::Operation& operation) noexcept
    {
        return expanderOf(operation) != nullptr;
    }

    std::optional<bil::Block> expand(const bil::Block& code, const Host& host, LoweringExpansion expansion)
    {
        // The f80s never made, and what converts out of them or packs them, on every host.
        const std::vector<bool> unmade = unmadeExtended(code);
        const auto extended = [&](std::uint32_t index)
        {
            const bil::Operation& operation = code.Operations[index];
            const bool reads = operation.Code == Opcode::FConvert || operation.Code == Opcode::PackF80Low || operation.Code == Opcode::PackF80High;
            return unmade[index] || (reads && unmade[operation.Operands[0]]);
        };
        const auto expanded = [&](std::uint32_t index)
        {
            if (!expandable(code.Operations[index]))
            {
                return false;
            }
            return expansion == LoweringExpansion::All || (host.Legal != nullptr && host.Legal(code, index) == Legality::Expanded);
        };
        bool any = false;
        for (std::uint32_t index = 0; index < code.Operations.size() && !any; index++)
        {
            any = extended(index) || expanded(index);
        }
        if (!any)
        {
            return std::nullopt;
        }
        bil::Block out{ .Layout = code.Layout, .Start = code.Start, .Operations = {} };
        out.Operations.reserve(code.Operations.size());
        bil::Builder builder(out);
        // Where each of code's values is in the copy.
        std::vector<std::uint32_t> moved(code.Operations.size());
        // The bits of each f80 never made, once something has read them.
        std::vector<std::optional<ExtendedBits>> bits(code.Operations.size());
        const auto operandOf = [&](std::uint32_t value, std::uint32_t operand)
        {
            return bil::Value{ moved[code.Operations[value].Operands[operand]] };
        };
        for (std::uint32_t index = 0; index < code.Operations.size(); index++)
        {
            const bil::Operation& operation = code.Operations[index];
            if (unmade[index])
            {
                continue;
            }
            const std::uint32_t count = bil::operandCount(operation);
            std::array<bil::Value, bil::MaxOperandCount> operands{};
            for (std::uint32_t i = 0; i < count; i++)
            {
                operands[i] = bil::Value{ moved[operation.Operands[i]] };
            }
            if (extended(index))
            {
                builder.setSource(operation.Source);
                const std::uint32_t made = operation.Operands[0];
                if (!bits[made])
                {
                    const bil::Operation& f80 = code.Operations[made];
                    bits[made] = f80.Code == Opcode::UnpackF80 ? ExtendedBits{ operandOf(made, 0), operandOf(made, 1) } : toExtended(builder, *binaryFormatOf(code.Operations[f80.Operands[0]].DataType), operandOf(made, 0));
                }
                if (operation.Code == Opcode::FConvert)
                {
                    moved[index] = fromExtended(builder, *binaryFormatOf(operation.DataType), bits[made]->Significand, bits[made]->Top, *roundingOf(code, operation.Operands[1])).Index;
                }
                else
                {
                    moved[index] = (operation.Code == Opcode::PackF80High ? bits[made]->Top : bits[made]->Significand).Index;
                }
                continue;
            }
            if (expanded(index))
            {
                builder.setSource(operation.Source);
                moved[index] = expanderOf(operation)(builder, operation, std::span(operands).first(count)).Index;
                continue;
            }
            bil::Operation& copied = out.Operations.emplace_back(operation);
            for (std::uint32_t i = 0; i < count; i++)
            {
                copied.Operands[i] = operands[i].Index;
            }
            moved[index] = static_cast<std::uint32_t>(out.Operations.size() - 1);
        }
        return out;
    }
}
