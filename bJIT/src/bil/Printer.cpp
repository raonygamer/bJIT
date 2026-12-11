#include "bil/Printer.hpp"

#include <format>
#include <iterator>
#include <string_view>

namespace bjit::bil
{
    namespace
    {
        constexpr std::string_view stopName(std::uint64_t reason) noexcept
        {
            constexpr std::string_view NameTable[] = { "none", "fault", "unsupportedinstruction", "undecodableinstruction", "kernelcall", "invalidtarget", "threadexit", "terminated" };
            return reason < std::size(NameTable) ? NameTable[reason] : "unknown";
        }

        constexpr std::string_view faultName(std::uint64_t kind) noexcept
        {
            constexpr std::string_view NameTable[] = { "accessviolation", "illegalinstruction", "arithmetic" };
            return kind < std::size(NameTable) ? NameTable[kind] : "unknown";
        }

        std::string slotName(const Block& block, std::uint64_t slot)
        {
            if (block.Layout == nullptr || slot >= block.Layout->size())
            {
                return std::format("s{}", slot);
            }
            return std::format("s{} ({})", slot, block.Layout->slot(static_cast<std::uint32_t>(slot)).Name);
        }

        std::string arrayName(const Block& block, std::uint64_t first)
        {
            const SlotArray* array = block.Layout != nullptr && first <= UINT32_MAX ? block.Layout->arrayAt(static_cast<std::uint32_t>(first)) : nullptr;
            if (array == nullptr)
            {
                return std::format("s{}", first);
            }
            return std::format("s{} ({})", first, array->Name);
        }
    }

    std::string printOperation(const Block& block, std::uint32_t index)
    {
        const Operation& operation = block.Operations[index];
        if (operation.Code >= Opcode::Count)
        {
            return std::format("unknown {}", static_cast<unsigned>(operation.Code));
        }
        const OpcodeInfo& opcode = info(operation.Code);
        std::string line;
        auto out = std::back_inserter(line);
        if (opcode.HasResult)
        {
            std::format_to(out, "%{} = ", index);
        }
        const auto operand = [&](std::uint32_t i)
        {
            return std::format("%{}", operation.Operands[i]);
        };
        // The type it computes in, where the slot or the operands do not already say it.
        const auto typed = [&](Type type)
        {
            std::format_to(out, "{}.{}", opcode.Name, typeName(type));
        };
        switch (opcode.Shape)
        {
        case Shape::Constant:
            typed(operation.DataType);
            if (operation.DataType == Type::F80)
            {
                std::format_to(out, " 0x{:04X}:{:016X}", operation.Auxiliary, operation.Immediate);
            }
            else
            {
                std::format_to(out, " 0x{:X}", operation.Immediate);
            }
            break;
        case Shape::GetState:
            std::format_to(out, "{} {}", opcode.Name, slotName(block, operation.Immediate));
            break;
        case Shape::SetState:
            std::format_to(out, "{} {}, {}", opcode.Name, slotName(block, operation.Immediate), operand(0));
            break;
        case Shape::GetStateAt:
            std::format_to(out, "{} {}[{}]", opcode.Name, arrayName(block, operation.Immediate), operand(0));
            break;
        case Shape::SetStateAt:
            std::format_to(out, "{} {}[{}], {}", opcode.Name, arrayName(block, operation.Immediate), operand(0), operand(1));
            break;
        case Shape::GetStateFromTop:
            std::format_to(out, "{} {}[{}]", opcode.Name, arrayName(block, operation.Immediate), operation.Auxiliary);
            break;
        case Shape::SetStateFromTop:
            std::format_to(out, "{} {}[{}], {}", opcode.Name, arrayName(block, operation.Immediate), operation.Auxiliary, operand(0));
            break;
        case Shape::PushState:
            std::format_to(out, "{} {}, {}", opcode.Name, arrayName(block, operation.Immediate), operand(0));
            break;
        case Shape::PopState:
        case Shape::HoldState:
            std::format_to(out, "{} {}, {}", opcode.Name, arrayName(block, operation.Immediate), operation.Auxiliary);
            break;
        case Shape::Extract:
            typed(operation.DataType);
            std::format_to(out, " {}, {}, {}", operand(0), operation.Immediate, operation.Auxiliary);
            break;
        case Shape::Insert:
            typed(operation.DataType);
            std::format_to(out, " {}, {}, {}, {}", operand(0), operand(1), operation.Immediate, operation.Auxiliary);
            break;
        case Shape::Unary:
        case Shape::Extend:
        case Shape::Truncate:
            typed(operation.DataType);
            std::format_to(out, " {}", operand(0));
            break;
        case Shape::Binary:
            typed(operation.DataType);
            std::format_to(out, " {}, {}", operand(0), operand(1));
            break;
        case Shape::Compare:
            typed(block.Operations[operation.Operands[0]].DataType);
            std::format_to(out, " {}, {}", operand(0), operand(1));
            break;
        case Shape::Flag:
            typed(block.Operations[operation.Operands[0]].DataType);
            std::format_to(out, " {}, {}, {}", operand(0), operand(1), operand(2));
            break;
        case Shape::FlagsOf: {
            // flagsof.dec.i32 %77, %0  ; u(PF,AF,ZF,SF,OF) p(CF): the flags it computes,
            // preserves and leaves unspecified, from its kind's definition.
            const FlagsDefinition& definition = definitionOf(kindOf(operation.Auxiliary));
            std::format_to(out, "{}.{}.{}", opcode.Name, definition.Name, typeName(widthOf(operation.Auxiliary)));
            for (std::uint32_t i = 0; i < operandCount(operation); i++)
            {
                std::format_to(out, "{}{}", i == 0 ? " " : ", ", operand(i));
            }
            constexpr std::string_view FlagNameTable[] = { "CF", "PF", "AF", "ZF", "SF", "OF" };
            constexpr std::string_view OutcomeTable[] = { "u", "p", "x" };
            std::format_to(out, "  ;");
            for (std::uint32_t outcome = 0; outcome < 3; outcome++)
            {
                std::string names;
                for (std::size_t flag = 0; flag < FlagOrder.size(); flag++)
                {
                    if (static_cast<std::uint32_t>(definition.Outcomes[flag]) == outcome)
                    {
                        names += std::format("{}{}", names.empty() ? "" : ",", FlagNameTable[flag]);
                    }
                }
                if (!names.empty())
                {
                    std::format_to(out, " {}({})", OutcomeTable[outcome], names);
                }
            }
            if (definition.CountZeroPreserves)
            {
                std::format_to(out, " count 0: p(all)");
            }
            break;
        }
        case Shape::Condition:
            if (operation.Code == Opcode::Condition)
            {
                std::format_to(out, "{}.{} {}", opcode.Name, conditionName(static_cast<std::uint32_t>(operation.Immediate)), operand(0));
            }
            else
            {
                std::format_to(out, "{} {}, {}", opcode.Name, operand(0), operation.Immediate);
            }
            break;
        case Shape::FlagsFrom:
        case Shape::FlagsBits:
            std::format_to(out, "{} {}", opcode.Name, operand(0));
            break;
        case Shape::Select:
        case Shape::CmpXchg:
            typed(operation.DataType);
            std::format_to(out, " {}, {}, {}", operand(0), operand(1), operand(2));
            break;
        case Shape::Load:
            typed(operation.DataType);
            std::format_to(out, " {}, {}", operand(0), orderingName(orderingOf(operation.Auxiliary)));
            break;
        case Shape::Store:
            typed(operation.DataType);
            std::format_to(out, " {}, {}, {}{}", operand(0), operand(1), orderingName(orderingOf(operation.Auxiliary)), (operation.Auxiliary & ThroughStackPointer) != 0 ? ", stack" : "");
            break;
        case Shape::CopyMemory:
        case Shape::FillMemory:
            typed(operation.DataType);
            std::format_to(out, " {}, {}, {}, {}", operand(0), operand(1), operand(2), orderingName(orderingOf(operation.Auxiliary)));
            break;
        case Shape::AtomicRMW:
            typed(operation.DataType);
            std::format_to(out, " {} {}, {}", atomicOperationName(static_cast<AtomicOperation>(operation.Immediate)), operand(0), operand(1));
            break;
        case Shape::Plain:
            if (opcode.HasResult)
            {
                typed(operation.DataType);
                break;
            }
            line += opcode.Name;
            break;
        case Shape::Conditional:
        case Shape::Target:
            line += opcode.Name;
            break;
        case Shape::FloatUnary:
        case Shape::FloatToInt:
        case Shape::Bitcast:
        case Shape::ToExtended:
            typed(operation.DataType);
            std::format_to(out, " {}", operand(0));
            break;
        case Shape::FloatBinary:
        case Shape::FloatRound:
        case Shape::FloatPrecision:
        case Shape::IntToFloat:
        case Shape::RoundedUnary:
        case Shape::FloatConvert:
            typed(operation.DataType);
            std::format_to(out, " {}, {}", operand(0), operand(1));
            break;
        case Shape::RoundedBinary:
        case Shape::FromExtended:
            typed(operation.DataType);
            std::format_to(out, " {}, {}, {}", operand(0), operand(1), operand(2));
            break;
        case Shape::FloatCompare:
            typed(block.Operations[operation.Operands[0]].DataType);
            std::format_to(out, " {}, {}", operand(0), operand(1));
            break;
        case Shape::VectorUnary:
        case Shape::SignMask:
            std::format_to(out, "{}.{} {}", opcode.Name, laneFormatName(static_cast<LaneFormat>(operation.Auxiliary)), operand(0));
            break;
        case Shape::RoundedVectorUnary:
            std::format_to(out, "{} {}, {}", opcode.Name, operand(0), operand(1));
            break;
        case Shape::RoundedVectorBinary:
            std::format_to(out, "{} {}, {}, {}", opcode.Name, operand(0), operand(1), operand(2));
            break;
        case Shape::VectorBinary:
        case Shape::VectorRound:
        case Shape::VectorShift:
            std::format_to(out, "{}.{} {}, {}", opcode.Name, laneFormatName(static_cast<LaneFormat>(operation.Auxiliary)), operand(0), operand(1));
            if (operation.Code == Opcode::VFCmp || operation.Code == Opcode::VShuffle)
            {
                std::format_to(out, ", 0x{:X}", operation.Immediate);
            }
            break;
        case Shape::ExtractLane:
            std::format_to(out, "{}.{} {}, {}", opcode.Name, laneFormatName(static_cast<LaneFormat>(operation.Auxiliary)), operand(0), operation.Immediate);
            break;
        case Shape::InsertLane:
            std::format_to(out, "{}.{} {}, {}, {}", opcode.Name, laneFormatName(static_cast<LaneFormat>(operation.Auxiliary)), operand(0), operand(1), operation.Immediate);
            break;
        }
        // What the control operations carry besides their shape's operands.
        switch (operation.Code)
        {
        case Opcode::FaultIf:
            std::format_to(out, " {}, {}", operand(0), faultName(operation.Immediate));
            break;
        case Opcode::ExitIf:
            std::format_to(out, " {}, 0x{:08X}", operand(0), operation.Immediate);
            break;
        case Opcode::Jump:
        case Opcode::Exit:
            std::format_to(out, " 0x{:08X}", operation.Immediate);
            break;
        case Opcode::Branch:
            std::format_to(out, " {}, 0x{:08X}, 0x{:08X}", operand(0), operation.Immediate, operation.Auxiliary);
            break;
        case Opcode::Indirect:
        case Opcode::Return:
            std::format_to(out, " {}", operand(0));
            break;
        case Opcode::Call:
            std::format_to(out, " 0x{:08X}, next 0x{:08X}", operation.Immediate, operation.Auxiliary);
            break;
        case Opcode::CallIndirect:
            std::format_to(out, " {}, next 0x{:08X}", operand(0), operation.Auxiliary);
            break;
        case Opcode::Stop:
            std::format_to(out, " {}", stopName(operation.Immediate));
            break;
        default:
            break;
        }
        return line;
    }

    std::string print(const Block& block)
    {
        std::string text = std::format("block 0x{:08X}\n", block.Start);
        for (std::uint32_t index = 0; index < block.Operations.size(); index++)
        {
            if (index == 0 || block.Operations[index].Source != block.Operations[index - 1].Source)
            {
                std::format_to(std::back_inserter(text), "  ; 0x{:08X}\n", block.Operations[index].Source);
            }
            std::format_to(std::back_inserter(text), "  {}\n", printOperation(block, index));
        }
        return text;
    }
}
