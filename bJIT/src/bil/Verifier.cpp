#include "bil/Verifier.hpp"

#include <format>
#include <optional>
#include <string>

namespace bjit::bil
{
    namespace
    {
        using Problem = std::optional<std::string>;

        Problem expectType(Type actual, Type expected, std::string_view what)
        {
            if (actual != expected)
            {
                return std::format("{} is {}, not {}", what, typeName(actual), typeName(expected));
            }
            return std::nullopt;
        }

        Problem checkSlot(const Block& block, std::uint64_t slot)
        {
            if (slot >= block.Layout->size())
            {
                return std::format("slot s{} is not in the layout", slot);
            }
            return std::nullopt;
        }

        Problem checkArray(const Block& block, const Op& op)
        {
            if (op.Immediate > UINT32_MAX || block.Layout->arrayAt(static_cast<std::uint32_t>(op.Immediate)) == nullptr)
            {
                return std::format("s{} starts no slot array", op.Immediate);
            }
            return std::nullopt;
        }

        // What the vector shapes require.
        Problem checkVector(const Block& block, const Op& op)
        {
            const auto operand = [&](std::uint32_t i)
            {
                return block.Ops[op.Operands[i]].DataType;
            };
            if (op.Auxiliary >= LaneFormatCount)
            {
                return std::format("lanes {} are unknown", op.Auxiliary);
            }
            const LaneFormat lanes = static_cast<LaneFormat>(op.Auxiliary);
            if (auto problem = expectType(operand(0), Type::V128, "operand 0"))
            {
                return problem;
            }
            switch (info(op.Code).Shape)
            {
            case Shape::VectorUnary:
            case Shape::SignMask:
                return std::nullopt;
            case Shape::VectorBinary:
                return expectType(operand(1), Type::V128, "operand 1");
            case Shape::VectorRound:
                return expectType(operand(1), Type::I32, "the rounding mode");
            case Shape::VectorShift:
                return expectType(operand(1), Type::I64, "the count");
            case Shape::ExtractLane:
                if (op.Immediate >= laneCount(lanes))
                {
                    return std::format("lane {} is not of {}", op.Immediate, laneFormatName(lanes));
                }
                return expectType(op.DataType, laneType(lanes), "the result");
            case Shape::InsertLane:
                if (op.Immediate >= laneCount(lanes))
                {
                    return std::format("lane {} is not of {}", op.Immediate, laneFormatName(lanes));
                }
                return expectType(operand(1), laneType(lanes), "the lane");
            default:
                return "its shape is unknown";
            }
        }

        // What op's shape requires of its operands and immediates.
        Problem checkShape(const Block& block, const Op& op)
        {
            const auto operand = [&](std::uint32_t i)
            {
                return block.Ops[op.Operands[i]].DataType;
            };
            const unsigned width = bitWidth(op.DataType);
            switch (info(op.Code).Shape)
            {
            case Shape::Constant:
                if (width < 64 && (op.Immediate >> width) != 0)
                {
                    return std::format("constant 0x{:X} does not fit {}", op.Immediate, typeName(op.DataType));
                }
                // An f80's sign and exponent are in Auxiliary.
                if (op.DataType == Type::F80 && op.Auxiliary > 0xFFFF)
                {
                    return std::format("sign and exponent 0x{:X} do not fit f80", op.Auxiliary);
                }
                return std::nullopt;
            case Shape::GetState:
                if (auto problem = checkSlot(block, op.Immediate))
                {
                    return problem;
                }
                return expectType(op.DataType, block.Layout->slot(static_cast<std::uint32_t>(op.Immediate)).DataType, "the result");
            case Shape::SetState:
                if (auto problem = checkSlot(block, op.Immediate))
                {
                    return problem;
                }
                return expectType(operand(0), block.Layout->slot(static_cast<std::uint32_t>(op.Immediate)).DataType, "the value");
            case Shape::GetStateAt:
                if (auto problem = checkArray(block, op))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(0), Type::I32, "the index"))
                {
                    return problem;
                }
                return expectType(op.DataType, block.Layout->slot(static_cast<std::uint32_t>(op.Immediate)).DataType, "the result");
            case Shape::SetStateAt:
                if (auto problem = checkArray(block, op))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(0), Type::I32, "the index"))
                {
                    return problem;
                }
                return expectType(operand(1), block.Layout->slot(static_cast<std::uint32_t>(op.Immediate)).DataType, "the value");
            case Shape::Extract:
                if (!isIn(operand(0), BitTypeMask) || op.Auxiliary == 0 || op.Auxiliary > width || op.Immediate + op.Auxiliary > bitWidth(operand(0)))
                {
                    return std::format("bits {}+{} of {} do not fit {}", op.Immediate, op.Auxiliary, typeName(operand(0)), typeName(op.DataType));
                }
                return std::nullopt;
            case Shape::Insert:
                if (auto problem = expectType(operand(0), op.DataType, "the value"))
                {
                    return problem;
                }
                if (!isIn(operand(1), BitTypeMask) || op.Auxiliary == 0 || op.Auxiliary > bitWidth(operand(1)) || op.Immediate + op.Auxiliary > width)
                {
                    return std::format("bits {}+{} of {} do not fit {}", op.Immediate, op.Auxiliary, typeName(operand(1)), typeName(op.DataType));
                }
                return std::nullopt;
            case Shape::Unary:
                return expectType(operand(0), op.DataType, "the operand");
            case Shape::Binary:
                if (auto problem = expectType(operand(0), op.DataType, "operand 0"))
                {
                    return problem;
                }
                return expectType(operand(1), op.DataType, "operand 1");
            case Shape::Extend:
                if (!isIn(operand(0), BitTypeMask) || bitWidth(operand(0)) >= width)
                {
                    return std::format("{} does not extend to {}", typeName(operand(0)), typeName(op.DataType));
                }
                return std::nullopt;
            case Shape::Truncate:
                if (!isIn(operand(0), IntegerTypeMask) || bitWidth(operand(0)) <= width)
                {
                    return std::format("{} does not truncate to {}", typeName(operand(0)), typeName(op.DataType));
                }
                return std::nullopt;
            case Shape::Compare:
                return expectType(operand(1), operand(0), "operand 1");
            case Shape::Flag:
                if (auto problem = expectType(operand(1), operand(0), "operand 1"))
                {
                    return problem;
                }
                return expectType(operand(2), Type::I1, "the carry");
            case Shape::Select:
                if (auto problem = expectType(operand(0), Type::I1, "the condition"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), op.DataType, "operand 1"))
                {
                    return problem;
                }
                return expectType(operand(2), op.DataType, "operand 2");
            case Shape::Load:
            case Shape::Store:
                if (op.Auxiliary > static_cast<std::uint32_t>(Ordering::Device))
                {
                    return std::format("ordering {} is unknown", op.Auxiliary);
                }
                if (auto problem = expectType(operand(0), Type::I32, "the address"))
                {
                    return problem;
                }
                if (info(op.Code).Shape == Shape::Store)
                {
                    return expectType(operand(1), op.DataType, "the value");
                }
                return std::nullopt;
            case Shape::AtomicRMW:
                if (op.Immediate >= static_cast<std::uint64_t>(AtomicOperation::Count))
                {
                    return std::format("atomic operation {} is unknown", op.Immediate);
                }
                if (auto problem = expectType(operand(0), Type::I32, "the address"))
                {
                    return problem;
                }
                return expectType(operand(1), op.DataType, "the value");
            case Shape::CmpXchg:
                if (auto problem = expectType(operand(0), Type::I32, "the address"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), op.DataType, "the expected value"))
                {
                    return problem;
                }
                return expectType(operand(2), op.DataType, "the desired value");
            case Shape::Plain:
                return std::nullopt;
            case Shape::Conditional:
                return expectType(operand(0), Type::I1, "the condition");
            case Shape::Target:
                return expectType(operand(0), Type::I32, "the target");
            case Shape::FloatUnary:
                return expectType(operand(0), op.DataType, "the operand");
            case Shape::FloatBinary:
                if (auto problem = expectType(operand(0), op.DataType, "operand 0"))
                {
                    return problem;
                }
                return expectType(operand(1), op.DataType, "operand 1");
            case Shape::RoundedUnary:
                if (auto problem = expectType(operand(0), op.DataType, "the operand"))
                {
                    return problem;
                }
                return expectType(operand(1), environmentType(op.DataType, op.DataType), "the environment");
            case Shape::RoundedBinary:
                if (auto problem = expectType(operand(0), op.DataType, "operand 0"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), op.DataType, "operand 1"))
                {
                    return problem;
                }
                return expectType(operand(2), environmentType(op.DataType, op.DataType), "the environment");
            case Shape::FloatRound:
                if (auto problem = expectType(operand(0), op.DataType, "the operand"))
                {
                    return problem;
                }
                return expectType(operand(1), Type::I32, "the rounding mode");
            case Shape::FloatCompare:
                if (!isIn(operand(0), FloatTypeMask))
                {
                    return std::format("{} is no float", typeName(operand(0)));
                }
                return expectType(operand(1), operand(0), "operand 1");
            case Shape::FloatToInt:
            case Shape::FloatConvert:
                if (!isIn(operand(0), FloatTypeMask) || operand(0) == op.DataType)
                {
                    return std::format("{} does not convert to {}", typeName(operand(0)), typeName(op.DataType));
                }
                if (op.Code == Opcode::FConvert)
                {
                    return expectType(operand(1), environmentType(operand(0), op.DataType), "the environment");
                }
                return std::nullopt;
            case Shape::IntToFloat:
                if (!isIn(operand(0), IntegerTypeMask))
                {
                    return std::format("{} is no integer", typeName(operand(0)));
                }
                return expectType(operand(1), Type::I32, "the rounding mode");
            case Shape::Bitcast:
                if (bitWidth(operand(0)) != width || operand(0) == op.DataType)
                {
                    return std::format("{} does not bitcast to {}", typeName(operand(0)), typeName(op.DataType));
                }
                return std::nullopt;
            case Shape::UnpackF80:
                if (auto problem = expectType(operand(0), Type::I64, "the significand"))
                {
                    return problem;
                }
                return expectType(operand(1), Type::I16, "the sign and exponent");
            case Shape::PackF80:
                return expectType(operand(0), Type::F80, "the operand");
            default:
                return checkVector(block, op);
            }
        }

        Problem checkOp(const Block& block, std::uint32_t index)
        {
            const Op& op = block.Ops[index];
            if (op.Code >= Opcode::Count)
            {
                return std::format("opcode {} is unknown", static_cast<unsigned>(op.Code));
            }
            const OpcodeInfo& opcode = info(op.Code);
            for (std::uint32_t i = 0; i < opcode.OperandCount; i++)
            {
                const std::uint32_t operand = op.Operands[i];
                if (operand >= index || !info(block.Ops[operand].Code).HasResult)
                {
                    return std::format("operand {} %{} is no earlier op's result", i, operand);
                }
            }
            // Comparisons and flags compute in their operands' type, and give an i1.
            const bool byOperand = opcode.Shape == Shape::Compare || opcode.Shape == Shape::Flag || opcode.Shape == Shape::FloatCompare;
            const Type computed = byOperand ? block.Ops[op.Operands[0]].DataType : op.DataType;
            if (opcode.Types != 0 && !isIn(computed, opcode.Types))
            {
                return std::format("{} does not take {}", opcode.Name, typeName(computed));
            }
            if (byOperand && op.DataType != Type::I1)
            {
                return std::format("the result is {}, not i1", typeName(op.DataType));
            }
            if (opcode.Terminator != (index + 1 == block.Ops.size()))
            {
                return opcode.Terminator ? "a terminator is not last" : "the last op is no terminator";
            }
            return checkShape(block, op);
        }
    }

    Result<void> verify(const Block& block)
    {
        if (block.Layout == nullptr)
        {
            return fail(ErrorCode::InvalidArgument, std::format("bil: block 0x{:08X}: no state layout", block.Start));
        }
        if (block.Ops.empty())
        {
            return fail(ErrorCode::InvalidArgument, std::format("bil: block 0x{:08X}: empty", block.Start));
        }
        for (std::uint32_t index = 0; index < block.Ops.size(); index++)
        {
            if (auto problem = checkOp(block, index))
            {
                return fail(ErrorCode::InvalidArgument, std::format("bil: block 0x{:08X}: op %{}: {}", block.Start, index, *problem));
            }
        }
        return {};
    }
}
