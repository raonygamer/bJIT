#include "bil/ValueForm.hpp"

namespace bjit::bil
{
    Offset offsetOf(const Block& block, std::uint32_t value)
    {
        Offset offset{ .Base = value, .Constant = 0 };
        for (;;)
        {
            const Op& op = block.Ops[offset.Base];
            if (op.Code == Opcode::Const)
            {
                offset.Constant += static_cast<std::uint32_t>(op.Immediate);
                offset.Base = Offset::Absolute;
                return offset;
            }
            if (op.DataType != Type::I32 || (op.Code != Opcode::Add && op.Code != Opcode::Sub))
            {
                return offset;
            }
            const Op& right = block.Ops[op.Operands[1]];
            const Op& left = block.Ops[op.Operands[0]];
            if (right.Code == Opcode::Const)
            {
                const auto constant = static_cast<std::uint32_t>(right.Immediate);
                offset.Constant += op.Code == Opcode::Add ? constant : 0u - constant;
                offset.Base = op.Operands[0];
            }
            else if (left.Code == Opcode::Const && op.Code == Opcode::Add)
            {
                offset.Constant += static_cast<std::uint32_t>(left.Immediate);
                offset.Base = op.Operands[1];
            }
            else
            {
                return offset;
            }
        }
    }

    std::uint32_t lowBits(const Block& block, std::uint32_t value, std::uint32_t width)
    {
        const Op& op = block.Ops[value];
        if (bitWidth(op.DataType) == width)
        {
            return value;
        }
        const auto widthOf = [&](std::uint32_t operand)
        {
            return bitWidth(block.Ops[operand].DataType);
        };
        const bool extends = op.Code == Opcode::ZeroExtend || op.Code == Opcode::SignExtend;
        if ((extends || op.Code == Opcode::Truncate) && widthOf(op.Operands[0]) >= width)
        {
            return lowBits(block, op.Operands[0], width);
        }
        if (op.Code == Opcode::Insert && op.Immediate == 0 && op.Auxiliary >= width && widthOf(op.Operands[1]) >= width)
        {
            return lowBits(block, op.Operands[1], width);
        }
        return 0xFFFFFFFF;
    }
}
