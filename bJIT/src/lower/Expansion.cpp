#include "lower/Expansion.hpp"

#include "bil/Builder.hpp"
#include "bil/Flags.hpp"
#include "lower/Host.hpp"

#include <array>
#include <initializer_list>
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
                // In 64 bits, where no masked count shifts every bit out.
                const Value count = b.binary(Opcode::And, operands[1], b.constant(type, 31));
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
                return b.select(b.compare(Opcode::Equal, count, b.constant(type, 0)), before, shiftedFlags);
            }
            case FlagsKind::RotateLeft:
            case FlagsKind::RotateRight: {
                const Value count = b.binary(Opcode::And, operands[1], b.constant(type, 31));
                const bool left = kind == FlagsKind::RotateLeft;
                const Value r = b.binary(left ? Opcode::RotateLeft : Opcode::RotateRight, a, count);
                const Value high = bitOf(b, r, width - 1);
                const Value out = left ? bitOf(b, r, 0) : high;
                const Value overflow = b.binary(Opcode::Xor, left ? out : high, left ? high : bitOf(b, r, width - 2));
                constexpr std::uint32_t Others = bil::bitOf(Flag::PF) | bil::bitOf(Flag::AF) | bil::bitOf(Flag::ZF) | bil::bitOf(Flag::SF);
                // OF where the count is 1.
                const Value once = b.binary(Opcode::And, overflow, widened(b, b.compare(Opcode::Equal, count, b.constant(type, 1))));
                const Value rotated = flagsFrom(b, either(b, { out, placed(b, once, Flag::OF), kept(b, before, Others) }));
                return b.select(b.compare(Opcode::Equal, count, b.constant(type, 0)), before, rotated);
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
            any = expanded(index);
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
        for (std::uint32_t index = 0; index < code.Operations.size(); index++)
        {
            const bil::Operation& operation = code.Operations[index];
            const std::uint32_t count = bil::operandCount(operation);
            std::array<bil::Value, bil::MaxOperandCount> operands{};
            for (std::uint32_t i = 0; i < count; i++)
            {
                operands[i] = bil::Value{ moved[operation.Operands[i]] };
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
