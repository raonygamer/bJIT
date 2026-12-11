#include "lower/Printer.hpp"

#include "bil/Printer.hpp"

#include <array>
#include <cstddef>
#include <format>
#include <string_view>

namespace bjit::lower
{
    namespace
    {
        // In ExitCode's order.
        constexpr std::array<std::string_view, ExitCodeCount> ExitNameTable = { "recorded", "stopped", "linked", "indirect", "dispatched", "stop", "call", "callindirect", "return", "faulted" };

        std::string printNone(const Operand&, const Host&)
        {
            return "none";
        }

        std::string printVirtual(const Operand& operand, const Host&)
        {
            return std::format("v{}", operand.Virtual);
        }

        std::string printHost(const Operand& operand, const Host& host)
        {
            return std::string(host.RegisterName(operand.Host));
        }

        std::string printMemory(const Operand& operand, const Host& host)
        {
            const AddressRegister& base = operand.Memory.Base;
            const std::string name = base.Virtual ? std::format("v{}", base.Number) : std::string(host.RegisterName(base.Host));
            if (operand.Memory.Guest && operand.Memory.Absolute)
            {
                return std::format("guest[{:#x}]:{}", operand.Memory.Displacement, operand.Memory.Size);
            }
            if (operand.Memory.Guest)
            {
                const AddressRegister& added = operand.Memory.Added;
                const std::string scaled = operand.Memory.Scale != 0 ? std::format("{}*{}", name, 1u << operand.Memory.Scale) : name;
                const std::string adding = !operand.Memory.Adds ? scaled : std::format("{}+{}", added.Virtual ? std::format("v{}", added.Number) : std::string(host.RegisterName(added.Host)), scaled);
                const std::string displaced = operand.Memory.Displacement != 0 ? std::format("{}{:+#x}", adding, operand.Memory.Displacement) : adding;
                return std::format("guest[{}]:{}", displaced, operand.Memory.Size);
            }
            if (operand.Memory.Adds)
            {
                const AddressRegister& added = operand.Memory.Added;
                return std::format("[{}+{}{:+#x}]:{}", name, added.Virtual ? std::format("v{}", added.Number) : std::string(host.RegisterName(added.Host)), operand.Memory.Displacement, operand.Memory.Size);
            }
            return std::format("[{}{:+#x}]:{}", name, operand.Memory.Displacement, operand.Memory.Size);
        }

        std::string printImmediate(const Operand& operand, const Host&)
        {
            return operand.Immediate < 0 ? std::format("-{:#x}", -static_cast<std::uint64_t>(operand.Immediate)) : std::format("{:#x}", operand.Immediate);
        }

        std::string printSlot(const Operand& operand, const Host&)
        {
            return std::format("s{}", operand.Slot);
        }

        std::string printLabelOperand(const Operand& operand, const Host&)
        {
            return std::format("L{}", operand.Label);
        }

        // In OperandKind's order.
        constexpr std::array<std::string (*)(const Operand&, const Host&), OperandKindCount> OperandTable = { &printNone, &printVirtual, &printHost, &printMemory, &printImmediate, &printSlot, &printLabelOperand };

        std::string printOperand(const Operand& operand, const Host& host)
        {
            return OperandTable[static_cast<std::size_t>(operand.Kind)](operand, host);
        }

        std::string printCopy(const Block&, const Instruction& instruction, const Host& host)
        {
            return std::format("copy {}, {}", printOperand(instruction.Operands[0], host), printOperand(instruction.Operands[1], host));
        }

        std::string printMarker(const Block& block, const Instruction& instruction, const Host&)
        {
            const Marker& marker = block.Markers[instruction.Detail];
            return std::format("; 0x{:08X}{}{}", marker.At, marker.Hooked ? " hooked" : "", marker.Watched ? " watched" : "");
        }

        std::string printCall(const Block&, const Instruction& instruction, const Host& host)
        {
            std::string text;
            std::uint32_t first = 0;
            if (instruction.OperandCount != 0 && instruction.Operands[0].Access == Access::Write)
            {
                text = printOperand(instruction.Operands[0], host) + " = ";
                first = 1;
            }
            text += "call";
            for (std::uint32_t i = first; i < instruction.OperandCount; i++)
            {
                text += i == first ? " " : ", ";
                text += printOperand(instruction.Operands[i], host);
            }
            return text;
        }

        std::string printNoDetail(const Block&, const Instruction&)
        {
            return {};
        }

        // The guest address an exit leaves for.
        std::string printTarget(const Block&, const Instruction& instruction)
        {
            return std::format(" 0x{:08X}", instruction.Detail);
        }

        // Why the thread stops, and where: the reason's and the fault's numbers.
        std::string printStop(const Block& block, const Instruction& instruction)
        {
            if (instruction.Detail >= block.Stops.size())
            {
                return std::format(" unknown{}", instruction.Detail);
            }
            const StopRecord& record = block.Stops[instruction.Detail];
            return std::format(" reason {} fault {} at 0x{:08X}", static_cast<std::uint32_t>(record.Reason), static_cast<std::uint32_t>(record.Fault), record.Source);
        }

        // A call's target and where its return goes on.
        std::string printCall(const Block&, const Instruction& instruction)
        {
            return std::format(" 0x{:08X} returning 0x{:08X}", instruction.Detail, instruction.Returns);
        }

        std::string printReturns(const Block&, const Instruction& instruction)
        {
            return std::format(" returning 0x{:08X}", instruction.Returns);
        }

        // What an exit's Detail is, in ExitCode's order.
        constexpr std::array<std::string (*)(const Block&, const Instruction&), ExitCodeCount> ExitDetailTable = { &printNoDetail, &printNoDetail, &printTarget, &printNoDetail, &printTarget, &printStop, &printCall, &printReturns, &printNoDetail, &printNoDetail };

        std::string printExit(const Block& block, const Instruction& instruction, const Host&)
        {
            const auto code = static_cast<std::size_t>(instruction.Exit);
            return std::format("exit {}{}{}{}", ExitNameTable[code], ExitDetailTable[code](block, instruction), instruction.StatusLeft ? " with status" : "", instruction.Condition == ExitCondition::Ended ? " if ended" : "");
        }

        std::string printHostInstruction(const Block&, const Instruction& instruction, const Host& host)
        {
            // The flags register it leaves, as a call's result is written.
            std::string text = instruction.FlagsWritten != NoRegister ? std::format("f{} = ", instruction.FlagsWritten) : std::string();
            text += nameOf(host, instruction);
            // One of no bits, which has only labels, is its name alone.
            if (instruction.Width != 0)
            {
                text += std::format(".{}", instruction.Width);
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount && i < MaxOperandCount; i++)
            {
                text += i == 0 ? " " : ", ";
                text += printOperand(instruction.Operands[i], host);
            }
            if (instruction.FlagsRead != NoRegister)
            {
                text += std::format(" by f{}", instruction.FlagsRead);
            }
            if (instruction.Landing != NoLabel)
            {
                text += std::format(" faults L{}", instruction.Landing);
            }
            return text;
        }

        std::string printLabel(const Block&, const Instruction& instruction, const Host&)
        {
            return std::format("L{}:", instruction.Detail);
        }

        // In InstructionKind's order.
        constexpr std::array<std::string (*)(const Block&, const Instruction&, const Host&), InstructionKindCount> KindTable = { &printCopy, &printMarker, &printCall, &printExit, &printHostInstruction, &printLabel };
    }

    std::string printInstruction(const Block& block, const Host& host, std::uint32_t index, const bil::Block* source)
    {
        const Instruction& instruction = block.Instructions[index];
        std::string text = KindTable[static_cast<std::size_t>(instruction.Kind)](block, instruction, host);
        if (source != nullptr && instruction.Operation != NoOperation)
        {
            text += "    ; " + bil::printOperation(*source, instruction.Operation);
        }
        return text;
    }

    std::string print(const Block& block, const Host& host, const bil::Block* source)
    {
        std::string text;
        // The truths first: they are the block's, and no instruction's.
        for (const Truth& truth : block.Truths)
        {
            const std::string condition = truth.Condition < host.Conditions.size() ? std::string(host.Conditions[truth.Condition]) : truth.Condition == WholeFlags ? std::string("whole")
                                                                                                                                                                   : std::format("unknown{}", truth.Condition);
            text += std::format("  truth v{} = f{} {}\n", truth.Value, truth.Flags, condition);
        }
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const InstructionKind kind = block.Instructions[index].Kind;
            if (kind != InstructionKind::Marker && kind != InstructionKind::Label)
            {
                text += "  ";
            }
            text += printInstruction(block, host, index, source);
            text += '\n';
        }
        return text;
    }
}
