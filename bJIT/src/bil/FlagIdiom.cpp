#include "bil/FlagIdiom.hpp"

namespace bjit::bil
{
    namespace
    {
        const Operation& opAt(const Block& block, std::uint32_t value)
        {
            return block.Operations[value];
        }

        // Parity's inner part: popcount(trunc(root, 8)), or popcount(root) of an i8.
        bool matchCount(const Block& block, std::uint32_t value, FlagMatch& match)
        {
            const Operation& count = opAt(block, value);
            if (count.Code != Opcode::PopCount)
            {
                return false;
            }
            const Operation& byte = opAt(block, count.Operands[0]);
            if (byte.Code == Opcode::Truncate && byte.DataType == Type::I8)
            {
                match.Root = byte.Operands[0];
                return true;
            }
            if (byte.DataType == Type::I8)
            {
                match.Root = count.Operands[0];
                return true;
            }
            return false;
        }
    }

    bool isConstant(const Block& block, std::uint32_t value, std::uint64_t constant)
    {
        const Operation& operation = opAt(block, value);
        return operation.Code == Opcode::Const && operation.Immediate == constant;
    }

    FlagMatch matchFlag(const Block& block, std::uint32_t value)
    {
        FlagMatch match;
        const Operation& operation = opAt(block, value);
        switch (operation.Code)
        {
        case Opcode::Const:
            match.Idiom = FlagIdiom::Constant;
            match.Index = operation.Immediate;
            return match;
        case Opcode::Equal:
        case Opcode::NotEqual: {
            if (isConstant(block, operation.Operands[1], 0))
            {
                match.Idiom = operation.Code == Opcode::Equal ? FlagIdiom::Zero : FlagIdiom::NonZero;
                match.Root = operation.Operands[0];
                return match;
            }
            const Operation& extended = opAt(block, operation.Operands[0]);
            if (operation.Code == Opcode::NotEqual && extended.Code == Opcode::SignExtend)
            {
                match.Idiom = FlagIdiom::Truncated;
                match.Root = extended.Operands[0];
                match.Wide = operation.Operands[1];
            }
            return match;
        }
        case Opcode::Extract: {
            if (operation.Auxiliary != 1)
            {
                return match;
            }
            const Operation& source = opAt(block, operation.Operands[0]);
            if (operation.Immediate == 4 && source.Code == Opcode::Xor && opAt(block, source.Operands[0]).Code == Opcode::Xor)
            {
                const Operation& inner = opAt(block, source.Operands[0]);
                match.Idiom = FlagIdiom::Adjust;
                match.Left = inner.Operands[0];
                match.Right = inner.Operands[1];
                match.Root = source.Operands[1];
                return match;
            }
            match.Idiom = FlagIdiom::Bit;
            match.Root = operation.Operands[0];
            match.Index = operation.Immediate;
            return match;
        }
        case Opcode::Not: {
            const Operation& low = opAt(block, operation.Operands[0]);
            if (low.Code == Opcode::Truncate && low.DataType == Type::I1 && matchCount(block, low.Operands[0], match))
            {
                match.Idiom = FlagIdiom::Parity;
            }
            return match;
        }
        case Opcode::AddCarry:
        case Opcode::SubBorrow:
        case Opcode::AddOverflow:
        case Opcode::SubOverflow:
            match.Idiom = operation.Code == Opcode::AddCarry || operation.Code == Opcode::SubBorrow ? FlagIdiom::Carry : FlagIdiom::Overflow;
            match.Root = value;
            match.Left = operation.Operands[0];
            match.Right = operation.Operands[1];
            match.Carry = operation.Operands[2];
            match.Code = operation.Code;
            return match;
        case Opcode::Xor:
            if (operation.DataType == Type::I1)
            {
                match.Idiom = FlagIdiom::Difference;
                match.Left = operation.Operands[0];
                match.Right = operation.Operands[1];
            }
            return match;
        default:
            return match;
        }
    }
}
