#include "bil/ValueForm.hpp"

namespace bjit::bil
{
    Offset offsetOf(const Block& block, std::uint32_t value)
    {
        Offset offset{ .Base = value, .Constant = 0 };
        for (;;)
        {
            const Operation& operation = block.Operations[offset.Base];
            if (operation.Code == Opcode::Const)
            {
                offset.Constant += static_cast<std::uint32_t>(operation.Immediate);
                offset.Base = Offset::Absolute;
                return offset;
            }
            if (operation.DataType != Type::I32 || (operation.Code != Opcode::Add && operation.Code != Opcode::Sub))
            {
                return offset;
            }
            const Operation& right = block.Operations[operation.Operands[1]];
            const Operation& left = block.Operations[operation.Operands[0]];
            if (right.Code == Opcode::Const)
            {
                const auto constant = static_cast<std::uint32_t>(right.Immediate);
                offset.Constant += operation.Code == Opcode::Add ? constant : 0u - constant;
                offset.Base = operation.Operands[0];
            }
            else if (left.Code == Opcode::Const && operation.Code == Opcode::Add)
            {
                offset.Constant += static_cast<std::uint32_t>(left.Immediate);
                offset.Base = operation.Operands[1];
            }
            else
            {
                return offset;
            }
        }
    }

    Offset indexOf(const Block& block, std::uint32_t value, std::uint32_t length)
    {
        const std::uint64_t low = length - 1;
        Offset offset{ .Base = value, .Constant = 0 };
        for (;;)
        {
            const Operation& operation = block.Operations[offset.Base];
            if (operation.Code == Opcode::Const)
            {
                offset.Constant = static_cast<std::uint32_t>((offset.Constant + operation.Immediate) & low);
                offset.Base = Offset::Absolute;
                return offset;
            }
            const Operation& left = block.Operations[operation.Operands[0]];
            const Operation& right = block.Operations[operation.Operands[1]];
            const bool integer = isIn(operation.DataType, IntegerTypeMask);
            if (integer && operation.Code == Opcode::And && right.Code == Opcode::Const && (right.Immediate & low) == low)
            {
                offset.Base = operation.Operands[0];
            }
            else if (integer && operation.Code == Opcode::And && left.Code == Opcode::Const && (left.Immediate & low) == low)
            {
                offset.Base = operation.Operands[1];
            }
            else if (integer && (operation.Code == Opcode::Add || operation.Code == Opcode::Sub) && right.Code == Opcode::Const)
            {
                const auto constant = static_cast<std::uint32_t>(right.Immediate);
                offset.Constant += operation.Code == Opcode::Add ? constant : 0u - constant;
                offset.Base = operation.Operands[0];
            }
            else if (integer && operation.Code == Opcode::Add && left.Code == Opcode::Const)
            {
                offset.Constant += static_cast<std::uint32_t>(left.Immediate);
                offset.Base = operation.Operands[1];
            }
            else
            {
                offset.Constant &= static_cast<std::uint32_t>(low);
                return offset;
            }
        }
    }

    std::uint32_t lowBits(const Block& block, std::uint32_t value, std::uint32_t width)
    {
        const Operation& operation = block.Operations[value];
        if (bitWidth(operation.DataType) == width)
        {
            return value;
        }
        const auto widthOf = [&](std::uint32_t operand)
        {
            return bitWidth(block.Operations[operand].DataType);
        };
        const bool extends = operation.Code == Opcode::ZeroExtend || operation.Code == Opcode::SignExtend;
        if ((extends || operation.Code == Opcode::Truncate) && widthOf(operation.Operands[0]) >= width)
        {
            return lowBits(block, operation.Operands[0], width);
        }
        if (operation.Code == Opcode::Insert && operation.Immediate == 0 && operation.Auxiliary >= width && widthOf(operation.Operands[1]) >= width)
        {
            return lowBits(block, operation.Operands[1], width);
        }
        return 0xFFFFFFFF;
    }
}
