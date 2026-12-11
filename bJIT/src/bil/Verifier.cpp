#include "bil/Verifier.hpp"

#include "support/Problem.hpp"

#include <bit>
#include <format>
#include <optional>
#include <string>

namespace bjit::bil
{
    namespace
    {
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

        Problem checkArray(const Block& block, const Operation& operation)
        {
            if (operation.Immediate > UINT32_MAX || block.Layout->arrayAt(static_cast<std::uint32_t>(operation.Immediate)) == nullptr)
            {
                return std::format("s{} starts no slot array", operation.Immediate);
            }
            return std::nullopt;
        }

        // What an operation from a stack's top requires of the array it names: that the
        // layout makes it a stack, of a top and of bits the operations can compute with.
        Problem checkStack(const Block& block, const Operation& operation)
        {
            if (auto problem = checkArray(block, operation))
            {
                return problem;
            }
            const StateLayout& layout = *block.Layout;
            const SlotArray& array = *layout.arrayAt(static_cast<std::uint32_t>(operation.Immediate));
            if (!array.isStack() || array.Top >= layout.size() || array.Held >= layout.size())
            {
                return std::format("s{} starts no stack", operation.Immediate);
            }
            if (!std::has_single_bit(array.Length))
            {
                return std::format("the stack's length {} is no power of two", array.Length);
            }
            if (auto problem = expectType(layout.slot(array.Top).DataType, Type::I32, "the stack's top"))
            {
                return problem;
            }
            const Type held = layout.slot(array.Held).DataType;
            if (!isIn(held, IntegerTypeMask) || bitWidth(held) > 32 || bitWidth(held) < array.Length)
            {
                return std::format("{} has no bit for each of the stack's {} entries", typeName(held), array.Length);
            }
            if (array.Cached != NoSlot && (array.Cached >= layout.size() || layout.slot(array.Cached).DataType != layout.slot(array.First).DataType))
            {
                return "the stack's cached top is no slot of its entries' type";
            }
            // A pop's count, from one, a depth, from none, and any other's position.
            const bool pops = operation.Code == Opcode::PopState;
            const bool counts = pops || operation.Code == Opcode::HoldState;
            if (operation.Auxiliary >= array.Length + (counts ? 1u : 0u) || (pops && operation.Auxiliary == 0))
            {
                return std::format("{} is not of the stack's {} entries", operation.Auxiliary, array.Length);
            }
            return std::nullopt;
        }

        // What the vector shapes require.
        Problem checkVector(const Block& block, const Operation& operation)
        {
            const auto operand = [&](std::uint32_t i)
            {
                return block.Operations[operation.Operands[i]].DataType;
            };
            if (operation.Auxiliary >= LaneFormatCount)
            {
                return std::format("lanes {} are unknown", operation.Auxiliary);
            }
            const LaneFormat lanes = static_cast<LaneFormat>(operation.Auxiliary);
            if (auto problem = expectType(operand(0), Type::V128, "operand 0"))
            {
                return problem;
            }
            switch (info(operation.Code).Shape)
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
                if (operation.Immediate >= laneCount(lanes))
                {
                    return std::format("lane {} is not of {}", operation.Immediate, laneFormatName(lanes));
                }
                return expectType(operation.DataType, laneType(lanes), "the result");
            case Shape::InsertLane:
                if (operation.Immediate >= laneCount(lanes))
                {
                    return std::format("lane {} is not of {}", operation.Immediate, laneFormatName(lanes));
                }
                return expectType(operand(1), laneType(lanes), "the lane");
            default:
                return "its shape is unknown";
            }
        }

        // What operation's shape requires of its operands and immediates.
        Problem checkShape(const Block& block, const Operation& operation)
        {
            const auto operand = [&](std::uint32_t i)
            {
                return block.Operations[operation.Operands[i]].DataType;
            };
            const unsigned width = bitWidth(operation.DataType);
            switch (info(operation.Code).Shape)
            {
            case Shape::Constant:
                if (width < 64 && (operation.Immediate >> width) != 0)
                {
                    return std::format("constant 0x{:X} does not fit {}", operation.Immediate, typeName(operation.DataType));
                }
                // An f80's sign and exponent are in Auxiliary.
                if (operation.DataType == Type::F80 && operation.Auxiliary > 0xFFFF)
                {
                    return std::format("sign and exponent 0x{:X} do not fit f80", operation.Auxiliary);
                }
                return std::nullopt;
            case Shape::GetState:
                if (auto problem = checkSlot(block, operation.Immediate))
                {
                    return problem;
                }
                return expectType(operation.DataType, block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType, "the result");
            case Shape::SetState:
                if (auto problem = checkSlot(block, operation.Immediate))
                {
                    return problem;
                }
                return expectType(operand(0), block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType, "the value");
            case Shape::GetStateAt:
                if (auto problem = checkArray(block, operation))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(0), Type::I32, "the index"))
                {
                    return problem;
                }
                return expectType(operation.DataType, block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType, "the result");
            case Shape::SetStateAt:
                if (auto problem = checkArray(block, operation))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(0), Type::I32, "the index"))
                {
                    return problem;
                }
                return expectType(operand(1), block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType, "the value");
            case Shape::GetStateFromTop:
                if (auto problem = checkStack(block, operation))
                {
                    return problem;
                }
                return expectType(operation.DataType, block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType, "the result");
            case Shape::SetStateFromTop:
            case Shape::PushState:
                if (auto problem = checkStack(block, operation))
                {
                    return problem;
                }
                return expectType(operand(0), block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate)).DataType, "the value");
            case Shape::PopState:
            case Shape::HoldState:
                return checkStack(block, operation);
            case Shape::Extract:
                if (!isIn(operand(0), BitTypeMask) || operation.Auxiliary == 0 || operation.Auxiliary > width || operation.Immediate + operation.Auxiliary > bitWidth(operand(0)))
                {
                    return std::format("bits {}+{} of {} do not fit {}", operation.Immediate, operation.Auxiliary, typeName(operand(0)), typeName(operation.DataType));
                }
                return std::nullopt;
            case Shape::Insert:
                if (auto problem = expectType(operand(0), operation.DataType, "the value"))
                {
                    return problem;
                }
                if (!isIn(operand(1), BitTypeMask) || operation.Auxiliary == 0 || operation.Auxiliary > bitWidth(operand(1)) || operation.Immediate + operation.Auxiliary > width)
                {
                    return std::format("bits {}+{} of {} do not fit {}", operation.Immediate, operation.Auxiliary, typeName(operand(1)), typeName(operation.DataType));
                }
                return std::nullopt;
            case Shape::Unary:
                return expectType(operand(0), operation.DataType, "the operand");
            case Shape::Binary:
                if (auto problem = expectType(operand(0), operation.DataType, "operand 0"))
                {
                    return problem;
                }
                return expectType(operand(1), operation.DataType, "operand 1");
            case Shape::Extend:
                if (!isIn(operand(0), BitTypeMask) || bitWidth(operand(0)) >= width)
                {
                    return std::format("{} does not extend to {}", typeName(operand(0)), typeName(operation.DataType));
                }
                return std::nullopt;
            case Shape::Truncate:
                if (!isIn(operand(0), IntegerTypeMask) || bitWidth(operand(0)) <= width)
                {
                    return std::format("{} does not truncate to {}", typeName(operand(0)), typeName(operation.DataType));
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
            case Shape::FlagsOf: {
                if (static_cast<std::size_t>(kindOf(operation.Auxiliary)) >= FlagsKindCount)
                {
                    return std::format("flags kind {} is unknown", operation.Auxiliary & 0xFF);
                }
                const FlagsDefinition& definition = definitionOf(kindOf(operation.Auxiliary));
                const Type data = widthOf(operation.Auxiliary);
                const bool compared = kindOf(operation.Auxiliary) == FlagsKind::FloatCompare;
                if (compared ? data != Type::F32 && data != Type::F64 : !isIn(data, IntegerTypeMask) || bitWidth(data) > 32)
                {
                    return std::format("flags of {} are not the i386's", typeName(data));
                }
                for (std::uint32_t i = 0; i < definition.DataOperands; i++)
                {
                    if (auto problem = expectType(operand(i), data, "a data operand"))
                    {
                        return problem;
                    }
                }
                if (definition.TakesFlags)
                {
                    return expectType(operand(definition.DataOperands), Type::Flags, "the flags before");
                }
                return std::nullopt;
            }
            case Shape::Condition:
                if (operation.Code == Opcode::Condition ? operation.Immediate > 15 : (StatusMask & (std::uint64_t{ 1 } << (operation.Immediate & 63))) == 0)
                {
                    return std::format("{} is no {}", operation.Immediate, operation.Code == Opcode::Condition ? "condition" : "flag");
                }
                return expectType(operand(0), Type::Flags, "the flags");
            case Shape::FlagsFrom:
                return expectType(operand(0), Type::I32, "the bits");
            case Shape::FlagsBits:
                return expectType(operand(0), Type::Flags, "the flags");
            case Shape::Select:
                if (auto problem = expectType(operand(0), Type::I1, "the condition"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), operation.DataType, "operand 1"))
                {
                    return problem;
                }
                return expectType(operand(2), operation.DataType, "operand 2");
            case Shape::Load:
            case Shape::Store:
                if ((operation.Auxiliary & OrderingMask) > static_cast<std::uint32_t>(Ordering::Device) || (operation.Auxiliary & ~(OrderingMask | MemoryFactMask)) != 0)
                {
                    return std::format("ordering {} is unknown", operation.Auxiliary);
                }
                if (auto problem = expectType(operand(0), Type::I32, "the address"))
                {
                    return problem;
                }
                if (info(operation.Code).Shape == Shape::Store)
                {
                    return expectType(operand(1), operation.DataType, "the value");
                }
                return std::nullopt;
            case Shape::CopyMemory:
            case Shape::FillMemory:
                if (operation.Auxiliary > static_cast<std::uint32_t>(Ordering::Device))
                {
                    return std::format("ordering {} is unknown", operation.Auxiliary);
                }
                if (auto problem = expectType(operand(0), Type::I32, "the destination"))
                {
                    return problem;
                }
                if (auto problem = info(operation.Code).Shape == Shape::CopyMemory ? expectType(operand(1), Type::I32, "the source") : expectType(operand(1), operation.DataType, "the value"))
                {
                    return problem;
                }
                return expectType(operand(2), Type::I64, "the count");
            case Shape::AtomicRMW:
                if (operation.Immediate >= static_cast<std::uint64_t>(AtomicOperation::Count))
                {
                    return std::format("atomic operation {} is unknown", operation.Immediate);
                }
                if (auto problem = expectType(operand(0), Type::I32, "the address"))
                {
                    return problem;
                }
                return expectType(operand(1), operation.DataType, "the value");
            case Shape::CmpXchg:
                if (auto problem = expectType(operand(0), Type::I32, "the address"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), operation.DataType, "the expected value"))
                {
                    return problem;
                }
                return expectType(operand(2), operation.DataType, "the desired value");
            case Shape::Plain:
                return std::nullopt;
            case Shape::Conditional:
                return expectType(operand(0), Type::I1, "the condition");
            case Shape::Target:
                return expectType(operand(0), Type::I32, "the target");
            case Shape::FloatUnary:
                return expectType(operand(0), operation.DataType, "the operand");
            case Shape::FloatBinary:
                if (auto problem = expectType(operand(0), operation.DataType, "operand 0"))
                {
                    return problem;
                }
                return expectType(operand(1), operation.DataType, "operand 1");
            case Shape::RoundedUnary:
                if (auto problem = expectType(operand(0), operation.DataType, "the operand"))
                {
                    return problem;
                }
                return expectType(operand(1), environmentType(operation.DataType, operation.DataType), "the environment");
            case Shape::RoundedBinary:
                if (auto problem = expectType(operand(0), operation.DataType, "operand 0"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), operation.DataType, "operand 1"))
                {
                    return problem;
                }
                return expectType(operand(2), environmentType(operation.DataType, operation.DataType), "the environment");
            case Shape::FloatRound:
                if (auto problem = expectType(operand(0), operation.DataType, "the operand"))
                {
                    return problem;
                }
                return expectType(operand(1), Type::I32, "the rounding mode");
            case Shape::FloatPrecision:
                if (auto problem = expectType(operand(0), operation.DataType, "the operand"))
                {
                    return problem;
                }
                return expectType(operand(1), Type::I16, "the control word");
            case Shape::FloatCompare:
                if (!isIn(operand(0), FloatTypeMask))
                {
                    return std::format("{} is no float", typeName(operand(0)));
                }
                return expectType(operand(1), operand(0), "operand 1");
            case Shape::FloatToInt:
            case Shape::FloatConvert:
                if (!isIn(operand(0), FloatTypeMask) || operand(0) == operation.DataType)
                {
                    return std::format("{} does not convert to {}", typeName(operand(0)), typeName(operation.DataType));
                }
                if (operation.Code == Opcode::FConvert)
                {
                    return expectType(operand(1), environmentType(operand(0), operation.DataType), "the environment");
                }
                return std::nullopt;
            case Shape::IntToFloat:
                if (!isIn(operand(0), IntegerTypeMask))
                {
                    return std::format("{} is no integer", typeName(operand(0)));
                }
                return expectType(operand(1), Type::I32, "the rounding mode");
            case Shape::Bitcast:
                if (bitWidth(operand(0)) != width || operand(0) == operation.DataType)
                {
                    return std::format("{} does not bitcast to {}", typeName(operand(0)), typeName(operation.DataType));
                }
                return std::nullopt;
            case Shape::FromExtended:
                if (auto problem = expectType(operand(0), Type::I64, "the significand"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), Type::I16, "the sign and exponent"))
                {
                    return problem;
                }
                return expectType(operand(2), Type::I16, "the control word");
            case Shape::ToExtended:
                return expectType(operand(0), Type::F64, "the operand");
            case Shape::RoundedVectorUnary:
                if (auto problem = expectType(operand(0), Type::V128, "the operand"))
                {
                    return problem;
                }
                return expectType(operand(1), Type::I32, "the environment");
            case Shape::RoundedVectorBinary:
                if (auto problem = expectType(operand(0), Type::V128, "operand 0"))
                {
                    return problem;
                }
                if (auto problem = expectType(operand(1), Type::V128, "operand 1"))
                {
                    return problem;
                }
                return expectType(operand(2), Type::I32, "the environment");
            default:
                return checkVector(block, operation);
            }
        }

        Problem checkOperation(const Block& block, std::uint32_t index)
        {
            const Operation& operation = block.Operations[index];
            if (operation.Code >= Opcode::Count)
            {
                return std::format("opcode {} is unknown", static_cast<unsigned>(operation.Code));
            }
            const OpcodeInfo& opcode = info(operation.Code);
            for (std::uint32_t i = 0; i < operandCount(operation); i++)
            {
                const std::uint32_t operand = operation.Operands[i];
                if (operand >= index || !info(block.Operations[operand].Code).HasResult)
                {
                    return std::format("operand {} %{} is no earlier operation's result", i, operand);
                }
            }
            // Comparisons and flags compute in their operands' type, and give an i1.
            const bool byOperand = opcode.Shape == Shape::Compare || opcode.Shape == Shape::Flag || opcode.Shape == Shape::FloatCompare;
            const Type computed = byOperand ? block.Operations[operation.Operands[0]].DataType : operation.DataType;
            if (opcode.Types != 0 && !isIn(computed, opcode.Types))
            {
                return std::format("{} does not take {}", opcode.Name, typeName(computed));
            }
            if (byOperand && operation.DataType != Type::I1)
            {
                return std::format("the result is {}, not i1", typeName(operation.DataType));
            }
            if (opcode.Terminator != (index + 1 == block.Operations.size()))
            {
                return opcode.Terminator ? "a terminator is not last" : "the last operation is no terminator";
            }
            return checkShape(block, operation);
        }
    }

    Result<void> verify(const Block& block)
    {
        if (block.Layout == nullptr)
        {
            return fail(ErrorCode::InvalidArgument, std::format("bil: block 0x{:08X}: no state layout", block.Start));
        }
        if (block.Operations.empty())
        {
            return fail(ErrorCode::InvalidArgument, std::format("bil: block 0x{:08X}: empty", block.Start));
        }
        for (std::uint32_t index = 0; index < block.Operations.size(); index++)
        {
            if (auto problem = checkOperation(block, index))
            {
                return fail(ErrorCode::InvalidArgument, std::format("bil: block 0x{:08X}: operation %{}: {}", block.Start, index, *problem));
            }
        }
        return {};
    }
}
