#include "bil/FlagIdiom.hpp"

namespace bjit::bil
{
    namespace
    {
        const Op& opAt(const Block& block, std::uint32_t value)
        {
            return block.Ops[value];
        }

        // Parity's inner part: popcount(trunc(root, 8)), or popcount(root) of an i8.
        bool matchCount(const Block& block, std::uint32_t value, FlagMatch& match)
        {
            const Op& count = opAt(block, value);
            if (count.Code != Opcode::PopCount)
            {
                return false;
            }
            const Op& byte = opAt(block, count.Operands[0]);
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
        const Op& op = opAt(block, value);
        return op.Code == Opcode::Const && op.Immediate == constant;
    }

    FlagMatch matchFlag(const Block& block, std::uint32_t value)
    {
        FlagMatch match;
        const Op& op = opAt(block, value);
        switch (op.Code)
        {
        case Opcode::Const:
            match.Idiom = FlagIdiom::Constant;
            match.Index = op.Immediate;
            return match;
        case Opcode::Equal:
        case Opcode::NotEqual: {
            if (isConstant(block, op.Operands[1], 0))
            {
                match.Idiom = op.Code == Opcode::Equal ? FlagIdiom::Zero : FlagIdiom::NonZero;
                match.Root = op.Operands[0];
                return match;
            }
            const Op& extended = opAt(block, op.Operands[0]);
            if (op.Code == Opcode::NotEqual && extended.Code == Opcode::SignExtend)
            {
                match.Idiom = FlagIdiom::Truncated;
                match.Root = extended.Operands[0];
                match.Wide = op.Operands[1];
            }
            return match;
        }
        case Opcode::Extract: {
            if (op.Auxiliary != 1)
            {
                return match;
            }
            const Op& source = opAt(block, op.Operands[0]);
            if (op.Immediate == 4 && source.Code == Opcode::Xor && opAt(block, source.Operands[0]).Code == Opcode::Xor)
            {
                const Op& inner = opAt(block, source.Operands[0]);
                match.Idiom = FlagIdiom::Adjust;
                match.Left = inner.Operands[0];
                match.Right = inner.Operands[1];
                match.Root = source.Operands[1];
                return match;
            }
            match.Idiom = FlagIdiom::Bit;
            match.Root = op.Operands[0];
            match.Index = op.Immediate;
            return match;
        }
        case Opcode::Not: {
            const Op& low = opAt(block, op.Operands[0]);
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
            match.Idiom = op.Code == Opcode::AddCarry || op.Code == Opcode::SubBorrow ? FlagIdiom::Carry : FlagIdiom::Overflow;
            match.Root = value;
            match.Left = op.Operands[0];
            match.Right = op.Operands[1];
            match.Carry = op.Operands[2];
            match.Code = op.Code;
            return match;
        case Opcode::Xor:
            if (op.DataType == Type::I1)
            {
                match.Idiom = FlagIdiom::Difference;
                match.Left = op.Operands[0];
                match.Right = op.Operands[1];
            }
            return match;
        default:
            return match;
        }
    }
}
