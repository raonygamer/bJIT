#include "lower/Settle.hpp"

#include "lower/Builder.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        constexpr std::string_view Stage = "settle";

        // What the host's flags hold as the block is walked, the stage's own tests
        // counted: the flags register an instruction left, none where what left them
        // named none, and whether a test of the stage's left them.
        struct Standing
        {
            std::uint32_t Flags = NoRegister;
            bool Tested = false;
        };

        void lose(Standing& standing) noexcept
        {
            standing = {};
        }

        // Where two ways meet, what both have: the flags register where it is one, and a
        // test where either made one.
        void meet(std::optional<Standing>& into, Standing standing) noexcept
        {
            if (!into)
            {
                into = standing;
                return;
            }
            into->Flags = into->Flags == standing.Flags ? into->Flags : NoRegister;
            into->Tested = into->Tested || standing.Tested;
        }

        // Whether the instruction before the index goes on into it.
        bool fallsInto(const Block& block, std::uint32_t index) noexcept
        {
            if (index == 0)
            {
                return true;
            }
            const Instruction& before = block.Instructions[index - 1];
            return before.Kind != InstructionKind::Exit || before.Condition != ExitCondition::Always;
        }

        // The truth of the flags register read by the condition, where the span has one.
        const Truth* truthOf(std::span<const Truth> truths, std::uint32_t flags, std::uint8_t condition)
        {
            const auto found = std::ranges::find_if(truths, [&](const Truth& truth)
            {
                return truth.Flags == flags && truth.Condition == condition;
            });
            return found == truths.end() ? nullptr : &*found;
        }

        // The values of conditions made so far, as the block is walked: the virtual
        // registers that a read of the flags by a condition wrote, and those the stage
        // made. A truth tells a read only where its value is one of them, made before the
        // read; the zero its value is set over is not it.
        struct Written
        {
            std::vector<bool> Registers;

            bool has(std::uint32_t value) const noexcept
            {
                return value < Registers.size() && Registers[value];
            }

            void add(std::uint32_t value)
            {
                if (value >= Registers.size())
                {
                    Registers.resize(value + 1, false);
                }
                Registers[value] = true;
            }

            void add(const Instruction& instruction, const Host& host)
            {
                if (instruction.Kind != InstructionKind::Host || !host.Instructions[instruction.Code].Conditional)
                {
                    return;
                }
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Virtual && operand.Access != Access::Read)
                    {
                        add(operand.Virtual);
                    }
                }
            }
        };

        // The truth of the flags register read by the condition whose value is written.
        const Truth* writtenTruthOf(std::span<const Truth> truths, const Written& written, std::uint32_t flags, std::uint8_t condition)
        {
            const auto found = std::ranges::find_if(truths, [&](const Truth& truth)
            {
                return truth.Flags == flags && truth.Condition == condition && written.has(truth.Value);
            });
            return found == truths.end() ? nullptr : &*found;
        }

        // A register to read a condition from: the value of the condition itself, or of
        // its opposite, which is set where the condition is not.
        struct Source
        {
            std::uint32_t Value = NoRegister;
            bool Opposite = false;
        };

        // Where the truths have the flags register read by the condition, made before the
        // read, the condition's own value first.
        Source sourceOf(std::span<const Truth> truths, const Written& written, const Host& host, std::uint32_t flags, std::uint8_t condition)
        {
            if (const Truth* truth = writtenTruthOf(truths, written, flags, condition))
            {
                return { .Value = truth->Value, .Opposite = false };
            }
            if (const Truth* truth = writtenTruthOf(truths, written, flags, host.Opposite(condition)))
            {
                return { .Value = truth->Value, .Opposite = true };
            }
            return {};
        }

        bool copiesFlags(const Instruction& instruction)
        {
            const auto isFlags = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::Flags;
            };
            return isFlags(instruction.Operands[0]) || isFlags(instruction.Operands[1]);
        }

        // Whether an instruction that is not the host's leaves the flags as they were: a
        // copy, but one of the flags themselves, and a marker that stores its address at
        // most. A hook's goes through the hook stub, and a watch's patch point has the
        // guest's flags in the host's; the other kinds have their own way with them.
        bool leavesFlags(const Block& block, const Instruction& instruction)
        {
            if (instruction.Kind == InstructionKind::Copy)
            {
                return !copiesFlags(instruction);
            }
            if (instruction.Kind == InstructionKind::Marker)
            {
                const Marker& marker = block.Markers[instruction.Detail];
                return !marker.Hooked && !marker.Watched;
            }
            return false;
        }

        // What a block's reads of flags registers become, and the values to make for
        // them.
        struct Plan
        {
            // For each instruction: whether it is a read made of a value; and whether it
            // reads the flags whole, or needs them so where it may fault, and has them
            // restored from a value before it.
            std::vector<bool> Tested;
            std::vector<bool> Restored;
            // The conditions that need a value and have no truth, each once.
            std::vector<Truth> Wanted;
            std::uint32_t Kept = 0;
        };

        // Walks the block as it will be once settled.
        std::expected<Plan, Failure> plan(const Block& block, const Host& host, bool kept)
        {
            Plan planned{ .Tested = std::vector<bool>(block.Instructions.size(), false), .Restored = std::vector<bool>(block.Instructions.size(), false), .Wanted = {}, .Kept = 0 };
            Standing standing;
            Written written;
            // Each label: the flags every way to it so far has. A block's ways go forward,
            // so a label has them all when it is reached.
            std::vector<std::optional<Standing>> reaching(block.LabelCount);
            for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
            {
                const Instruction& instruction = block.Instructions[index];
                if (instruction.Kind == InstructionKind::Label)
                {
                    if (fallsInto(block, index))
                    {
                        meet(reaching[instruction.Detail], standing);
                    }
                    standing = reaching[instruction.Detail].value_or(Standing{});
                    continue;
                }
                if (instruction.Kind != InstructionKind::Host)
                {
                    if (!leavesFlags(block, instruction))
                    {
                        lose(standing);
                    }
                    continue;
                }
                const HostInstruction& known = host.Instructions[instruction.Code];
                if (readsFlags(known.Flags) && instruction.FlagsRead == NoRegister && standing.Tested)
                {
                    return std::unexpected(Failure{ .Stage = Stage, .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: {} names no flags register, and would read the flags of a test made for the read before it", index, nameOf(host, instruction)) });
                }
                if (instruction.FlagsRead != NoRegister)
                {
                    if (kept && standing.Flags == instruction.FlagsRead)
                    {
                        planned.Kept++;
                    }
                    else if (!known.Conditional)
                    {
                        // Restored whole from where the flags register is left.
                        planned.Restored[index] = true;
                        if (truthOf(planned.Wanted, instruction.FlagsRead, WholeFlags) == nullptr)
                        {
                            planned.Wanted.push_back({ .Flags = instruction.FlagsRead, .Condition = WholeFlags, .Value = NoRegister });
                        }
                        standing = { .Flags = NoRegister, .Tested = true };
                    }
                    else
                    {
                        planned.Tested[index] = true;
                        const bool told = sourceOf(block.Truths, written, host, instruction.FlagsRead, instruction.FlagCondition).Value != NoRegister;
                        if (!told && truthOf(planned.Wanted, instruction.FlagsRead, instruction.FlagCondition) == nullptr && truthOf(planned.Wanted, instruction.FlagsRead, host.Opposite(instruction.FlagCondition)) == nullptr)
                        {
                            planned.Wanted.push_back({ .Flags = instruction.FlagsRead, .Condition = instruction.FlagCondition, .Value = NoRegister });
                        }
                        standing = { .Flags = NoRegister, .Tested = true };
                    }
                }
                // An access faults before it writes the flags, and a jump writes none.
                if (instruction.Landing != NoLabel)
                {
                    meet(reaching[instruction.Landing], standing);
                }
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    if (instruction.Operands[i].Kind == OperandKind::Label)
                    {
                        meet(reaching[instruction.Operands[i].Label], standing);
                    }
                }
                if (writesFlags(known.Flags))
                {
                    standing = { .Flags = instruction.FlagsWritten, .Tested = false };
                }
                written.add(instruction, host);
            }
            return planned;
        }
    }

    std::expected<Settled, Failure> settle(Block block, const Host& host, bool kept)
    {
        auto planned = plan(block, host, kept);
        if (!planned)
        {
            return std::unexpected(std::move(planned.error()));
        }
        // With every read kept, the block is settled as it is.
        if (std::ranges::find(planned->Tested, true) == planned->Tested.end() && std::ranges::find(planned->Restored, true) == planned->Restored.end())
        {
            return Settled{ .Code = std::move(block), .Kept = planned->Kept, .Tested = 0, .Made = 0 };
        }
        Settled settled{ .Code = { .Start = block.Start, .Registers = block.Registers, .Instructions = {}, .Markers = block.Markers, .Calls = block.Calls, .Stops = block.Stops, .Truths = block.Truths, .LabelCount = block.LabelCount }, .Kept = planned->Kept, .Tested = 0, .Made = static_cast<std::uint32_t>(planned->Wanted.size()) };
        settled.Code.Instructions.reserve(block.Instructions.size() + planned->Wanted.size() * 2);
        Builder out(settled.Code);
        Written written;
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const Instruction& instruction = block.Instructions[index];
            if (planned->Restored[index])
            {
                const Truth* whole = truthOf(settled.Code.Truths, instruction.FlagsRead, WholeFlags);
                if (whole == nullptr)
                {
                    return std::unexpected(Failure{ .Stage = Stage, .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: no instruction before it leaves the flags register it needs", index) });
                }
                host.RestoreFlags(out, whole->Value, NoRegister, instruction.Operation);
                Instruction restored = instruction;
                restored.FlagsRead = NoRegister;
                settled.Code.Instructions.push_back(restored);
                settled.Restored++;
            }
            else if (!planned->Tested[index])
            {
                settled.Code.Instructions.push_back(instruction);
            }
            else
            {
                // The value is a truth's by now: the block's own, or one made where the
                // flags register is left, which is before any read of it.
                const Source from = sourceOf(settled.Code.Truths, written, host, instruction.FlagsRead, instruction.FlagCondition);
                if (from.Value == NoRegister)
                {
                    return std::unexpected(Failure{ .Stage = Stage, .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: no instruction before it leaves the flags register it reads", index) });
                }
                host.TestValue(out, from.Value, instruction.Operation);
                Instruction tested = instruction;
                tested.FlagsRead = NoRegister;
                tested.FlagCondition = from.Opposite ? host.Opposite(host.ValueSet) : host.ValueSet;
                settled.Code.Instructions.push_back(tested);
                settled.Tested++;
            }
            written.add(instruction, host);
            if (instruction.Kind != InstructionKind::Host || instruction.FlagsWritten == NoRegister)
            {
                continue;
            }
            // The values wanted of the flags as this instruction leaves them, made while
            // they stand: what makes one leaves them for the next, and for whatever of
            // the block's own reads them here.
            for (const Truth& wanted : planned->Wanted)
            {
                if (wanted.Flags != instruction.FlagsWritten)
                {
                    continue;
                }
                if (wanted.Condition == WholeFlags)
                {
                    const std::uint32_t value = out.add(bil::Type::I64);
                    host.MakeFlags(out, value, wanted.Flags, instruction.Operation);
                    out.truth(wanted.Flags, WholeFlags, value);
                    written.add(value);
                    continue;
                }
                const std::uint32_t value = out.add(bil::Type::I1);
                host.MakeValue(out, value, wanted.Condition, NoRegister, instruction.Operation);
                out.truth(wanted.Flags, wanted.Condition, value);
                written.add(value);
            }
        }
        return settled;
    }
}
