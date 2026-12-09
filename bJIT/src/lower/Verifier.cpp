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

        // What the verifier has seen of a block where it checks an instruction.
        struct Progress
        {
            // The virtual registers written so far.
            std::vector<bool> Written;
            // Whether the flags are as a host instruction left them.
            bool FlagsHeld = false;
        };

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

        Problem checkCopy(const Block& block, const Host&, std::uint32_t index, const Progress&)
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
            if (to.Kind == OperandKind::Immediate || from.Kind == OperandKind::Immediate)
            {
                return "a copy has an immediate";
            }
            const auto addressed = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Memory && operand.Memory.Base.Virtual;
            };
            if (addressed(to) || addressed(from))
            {
                return "a copy's memory is addressed by a register of the block's own";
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

        Problem checkMarker(const Block& block, const Host&, std::uint32_t index, const Progress&)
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

        Problem checkCall(const Block& block, const Host&, std::uint32_t index, const Progress&)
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
                if (operand.Kind != OperandKind::Virtual && operand.Kind != OperandKind::Slot)
                {
                    return std::format("a call's operand {} is neither a virtual register nor a spill slot", i);
                }
                if (operand.Access == Access::ReadWrite || (operand.Access == Access::Write && i != 0))
                {
                    return std::format("a call writes operand {}", i);
                }
            }
            return std::nullopt;
        }

        Problem checkExit(const Block& block, const Host&, std::uint32_t index, const Progress&)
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

        // What an operand of each kind is to a host instruction, in OperandKind's order: a
        // spill slot is nothing to one.
        constexpr std::array<OperandKinds, 6> OperandKindTable = { 0, RegisterKind, RegisterKind, MemoryKind, ImmediateKind, 0 };

        Problem checkHost(const Block& block, const Host& host, std::uint32_t index, const Progress& progress)
        {
            const Instruction& instruction = block.Instructions[index];
            if (instruction.Code >= host.Instructions.size())
            {
                return std::format("{} has no instruction {}", host.Name, instruction.Code);
            }
            const HostInstruction& known = host.Instructions[instruction.Code];
            if (instruction.OperandCount != known.OperandCount)
            {
                return std::format("{} has {} operands, not {}", known.Name, instruction.OperandCount, known.OperandCount);
            }
            if (instruction.Width != 8 && instruction.Width != 16 && instruction.Width != 32 && instruction.Width != 64)
            {
                return std::format("{} is of {} bits", known.Name, instruction.Width);
            }
            if (readsFlags(known.Flags) && !progress.FlagsHeld)
            {
                return std::format("{} reads flags that no instruction of the host's left", known.Name);
            }
            bool addressed = false;
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Access != known.Accesses[i])
                {
                    return std::format("{}'s operand {} is not accessed as the instruction does", known.Name, i);
                }
                if (operand.Kind == OperandKind::Immediate && writes(operand.Access))
                {
                    return std::format("{} writes an immediate", known.Name);
                }
                if (operand.Kind == OperandKind::Slot)
                {
                    return std::format("{}'s operand {} is a spill slot, which only copies and calls take", known.Name, i);
                }
                if (known.Kinds[i] != AnyKind && (known.Kinds[i] & OperandKindTable[static_cast<std::size_t>(operand.Kind)]) == 0)
                {
                    return std::format("{}'s operand {} is of a kind the instruction does not take there", known.Name, i);
                }
                if (operand.Kind == OperandKind::Memory && addressed)
                {
                    return std::format("{} has two operands in memory", known.Name);
                }
                addressed = addressed || operand.Kind == OperandKind::Memory;
                // An operand read too has the rest of its register as it was.
                const bool isRegister = operand.Kind == OperandKind::Virtual || operand.Kind == OperandKind::Host;
                if (isRegister && operand.Access == Access::Write && known.widthOf(i, instruction.Width) < NarrowestRegisterWrite)
                {
                    return std::format("{} writes {} bits of a register, and leaves the rest", known.Name, known.widthOf(i, instruction.Width));
                }
            }
            return std::nullopt;
        }

        // In InstructionKind's order.
        constexpr std::array<Problem (*)(const Block&, const Host&, std::uint32_t, const Progress&), InstructionKindCount> KindTable = { &checkCopy, &checkMarker, &checkCall, &checkExit, &checkHost };

        // Whether the flags are as a host instruction left them after an instruction, held
        // being whether they were before it. A copy leaves them, but one of the flags
        // themselves.
        bool heldAfterCopy(const Instruction& instruction, const Host&, bool held)
        {
            const auto isFlags = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::Flags;
            };
            return held && !isFlags(instruction.Operands[0]) && !isFlags(instruction.Operands[1]);
        }

        // What a marker's, a call's and an exit's code does with the flags is its own.
        bool heldAfterNone(const Instruction&, const Host&, bool)
        {
            return false;
        }

        bool heldAfterHost(const Instruction& instruction, const Host& host, bool held)
        {
            return held || writesFlags(host.Instructions[instruction.Code].Flags);
        }

        // In InstructionKind's order.
        constexpr std::array<bool (*)(const Instruction&, const Host&, bool), InstructionKindCount> HeldTable = { &heldAfterCopy, &heldAfterNone, &heldAfterNone, &heldAfterNone, &heldAfterHost };

        // The operands every kind's must be: of a kind, virtual registers that exist and are
        // read only once written, and spill slots only once placed, with no virtual
        // register left.
        Problem checkOperands(const Block& block, const Instruction& instruction, bool placed, const std::vector<bool>& written)
        {
            if (instruction.OperandCount > MaxOperandCount)
            {
                return std::format("{} operands", instruction.OperandCount);
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::None || operand.Kind > OperandKind::Slot)
                {
                    return std::format("operand {} is of no kind", i);
                }
                if (operand.Kind == OperandKind::Slot && !placed)
                {
                    return std::format("operand {} is a spill slot before placement", i);
                }
                // The register of the block's own that the operand names, and whether the
                // instruction reads it: one that addresses memory always is.
                const bool addresses = operand.Kind == OperandKind::Memory && operand.Memory.Base.Virtual;
                if (operand.Kind != OperandKind::Virtual && !addresses)
                {
                    continue;
                }
                const std::uint32_t named = addresses ? operand.Memory.Base.Number : operand.Virtual;
                if (placed)
                {
                    return std::format("v{} has no place", named);
                }
                if (named >= block.Registers.size())
                {
                    return std::format("v{} is not in the block", named);
                }
                if ((addresses || reads(operand.Access)) && !written[named])
                {
                    return std::format("v{} is read before it is written", named);
                }
                if (addresses && block.Registers[named].Class != RegisterClass::General)
                {
                    return std::format("v{} addresses memory, and is not a general register", named);
                }
            }
            return std::nullopt;
        }
    }

    std::expected<void, Violation> verify(const Block& block, const Host& host, bool placed)
    {
        Progress progress{ .Written = std::vector<bool>(block.Registers.size(), false), .FlagsHeld = false };
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const Instruction& instruction = block.Instructions[index];
            const auto kind = static_cast<std::size_t>(instruction.Kind);
            if (kind >= KindTable.size())
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = "its kind is unknown" });
            }
            Problem problem = checkOperands(block, instruction, placed, progress.Written);
            if (!problem)
            {
                problem = KindTable[kind](block, host, index, progress);
            }
            if (problem)
            {
                return std::unexpected(Violation{ .Instruction = index, .Reason = std::move(*problem) });
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::Virtual && writes(operand.Access))
                {
                    progress.Written[operand.Virtual] = true;
                }
            }
            progress.FlagsHeld = HeldTable[kind](instruction, host, progress.FlagsHeld);
        }
        if (block.Instructions.empty() || block.Instructions.back().Kind != InstructionKind::Exit || block.Instructions.back().Condition != ExitCondition::Always)
        {
            const auto last = static_cast<std::uint32_t>(block.Instructions.empty() ? 0 : block.Instructions.size() - 1);
            return std::unexpected(Violation{ .Instruction = last, .Reason = "the block does not end with an exit always taken" });
        }
        return {};
    }
}
