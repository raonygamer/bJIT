#include "lower/Verifier.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        using Problem = std::optional<std::string>;

        // The class of the register an operand is, if it is one.
        std::optional<RegisterClass> registerClass(const Block& block, const Operand& operand)
        {
            if (operand.Kind == OperandKind::Virtual)
            {
                return block.Registers[operand.Virtual].Class;
            }
            if (operand.Kind == OperandKind::Host)
            {
                return operand.Host.Class;
            }
            return std::nullopt;
        }

        Problem checkCopy(const Block& block, std::uint32_t index)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 2)
            {
                return std::format("a copy has {} operands, not 2", instruction.OperandCount);
            }
            const Operand& to = instruction.Operands[0];
            const Operand& from = instruction.Operands[1];
            if (to.Access != Access::Write || from.Access != Access::Read)
            {
                return "a copy writes operand 0 and reads operand 1";
            }
            const std::optional<RegisterClass> toClass = registerClass(block, to);
            const std::optional<RegisterClass> fromClass = registerClass(block, from);
            if (!toClass && !fromClass)
            {
                return "a copy has no register";
            }
            if (toClass && fromClass && *toClass != *fromClass)
            {
                return "a copy is between registers of two classes";
            }
            return std::nullopt;
        }

        Problem checkMarker(const Block& block, std::uint32_t index)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 0)
            {
                return "a marker has operands";
            }
            if (instruction.Detail >= block.Markers.size())
            {
                return std::format("marker {} is not in the block", instruction.Detail);
            }
            return std::nullopt;
        }

        Problem checkCall(const Block& block, std::uint32_t index)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.Detail >= block.Calls.size())
            {
                return std::format("call {} is not in the block", instruction.Detail);
            }
            if (block.Calls[instruction.Detail].Run == nullptr)
            {
                return "a call has no handler";
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind != OperandKind::Virtual)
                {
                    return std::format("a call's operand {} is not a virtual register", i);
                }
                if (operand.Access == Access::Write && i != 0)
                {
                    return std::format("a call writes operand {}", i);
                }
            }
            return std::nullopt;
        }

        Problem checkExit(const Block& block, std::uint32_t index)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.OperandCount != 0)
            {
                return "an exit has operands";
            }
            const bool last = index + 1 == block.Instructions.size();
            if (instruction.Condition == ExitCondition::Always && !last)
            {
                return "instructions follow an exit always taken";
            }
            if (instruction.Condition == ExitCondition::Ended && (index == 0 || block.Instructions[index - 1].Kind != InstructionKind::Call))
            {
                return "an exit taken where a call ended the block follows no call";
            }
            const auto called = [](const Instruction& earlier)
            {
                return earlier.Kind == InstructionKind::Call;
            };
            if (instruction.Exit == ExitCode::Recorded && std::none_of(block.Instructions.begin(), block.Instructions.begin() + index, called))
            {
                return "an exit as recorded has no call before it to record it";
            }
            return std::nullopt;
        }

        // In InstructionKind's order.
        constexpr std::array<Problem (*)(const Block&, std::uint32_t), 4> KindTable = { &checkCopy, &checkMarker, &checkCall, &checkExit };

        // The operands every kind's must be: of a kind, virtual registers that exist, and
        // read only once written.
        Problem checkOperands(const Block& block, const Instruction& instruction, std::vector<bool>& written)
        {
            if (instruction.OperandCount > MaxOperandCount)
            {
                return std::format("{} operands", instruction.OperandCount);
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::None)
                {
                    return std::format("operand {} is none", i);
                }
                if (operand.Kind != OperandKind::Virtual)
                {
                    continue;
                }
                if (operand.Virtual >= block.Registers.size())
                {
                    return std::format("v{} is not in the block", operand.Virtual);
                }
                if (operand.Access == Access::Read && !written[operand.Virtual])
                {
                    return std::format("v{} is read before it is written", operand.Virtual);
                }
            }
            return std::nullopt;
        }
    }

    std::expected<void, Violation> verify(const Block& block)
    {
        std::vector<bool> written(block.Registers.size(), false);
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const Instruction& instruction = block.Instructions[index];
            if (static_cast<std::size_t>(instruction.Kind) >= KindTable.size())
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = "its kind is unknown" });
            }
            Problem problem = checkOperands(block, instruction, written);
            if (!problem)
            {
                problem = KindTable[static_cast<std::size_t>(instruction.Kind)](block, index);
            }
            if (problem)
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = std::move(*problem) });
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::Virtual && operand.Access == Access::Write)
                {
                    written[operand.Virtual] = true;
                }
            }
        }
        if (block.Instructions.empty() || block.Instructions.back().Kind != InstructionKind::Exit || block.Instructions.back().Condition != ExitCondition::Always)
        {
            const auto last = static_cast<std::uint32_t>(block.Instructions.empty() ? 0 : block.Instructions.size() - 1);
            return std::unexpected(Violation{ .Instruction = last, .Reason = "the block does not end with an exit always taken" });
        }
        return {};
    }
}
