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

        // The truth of the flags register read by the condition, where the span has one.
        const Truth* truthOf(std::span<const Truth> truths, std::uint32_t flags, std::uint8_t condition)
        {
            const auto found = std::ranges::find_if(truths, [&](const Truth& truth)
            {
                return truth.Flags == flags && truth.Condition == condition;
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

        // Where the truths have the flags register read by the condition, the condition's
        // own value first.
        Source sourceOf(std::span<const Truth> truths, const Host& host, std::uint32_t flags, std::uint8_t condition)
        {
            if (const Truth* truth = truthOf(truths, flags, condition))
            {
                return { .Value = truth->Value, .Opposite = false };
            }
            if (const Truth* truth = truthOf(truths, flags, host.Opposite(condition)))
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

        // What a block's reads of flags registers become, and the values to make for
        // them.
        struct Plan
        {
            // For each instruction: whether it is a read made of a value.
            std::vector<bool> Tested;
            // The conditions that need a value and have no truth, each once.
            std::vector<Truth> Wanted;
            std::uint32_t Kept = 0;
        };

        // Walks the block as it will be once settled.
        std::expected<Plan, Failure> plan(const Block& block, const Host& host, bool kept)
        {
            Plan planned{ .Tested = std::vector<bool>(block.Instructions.size(), false), .Wanted = {}, .Kept = 0 };
            Standing standing;
            for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
            {
                const Instruction& instruction = block.Instructions[index];
                if (instruction.Kind != InstructionKind::Host)
                {
                    // A copy leaves the flags, but one of the flags themselves; the other
                    // kinds have their own way with them.
                    if (instruction.Kind != InstructionKind::Copy || copiesFlags(instruction))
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
                    else
                    {
                        planned.Tested[index] = true;
                        const bool told = sourceOf(block.Truths, host, instruction.FlagsRead, instruction.FlagCondition).Value != NoRegister;
                        if (!told && truthOf(planned.Wanted, instruction.FlagsRead, instruction.FlagCondition) == nullptr && truthOf(planned.Wanted, instruction.FlagsRead, host.Opposite(instruction.FlagCondition)) == nullptr)
                        {
                            planned.Wanted.push_back({ .Flags = instruction.FlagsRead, .Condition = instruction.FlagCondition, .Value = NoRegister });
                        }
                        standing = { .Flags = NoRegister, .Tested = true };
                    }
                }
                if (writesFlags(known.Flags))
                {
                    standing = { .Flags = instruction.FlagsWritten, .Tested = false };
                }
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
        if (std::ranges::find(planned->Tested, true) == planned->Tested.end())
        {
            return Settled{ .Code = std::move(block), .Kept = planned->Kept, .Tested = 0, .Made = 0 };
        }
        Settled settled{ .Code = { .Start = block.Start, .Registers = block.Registers, .Instructions = {}, .Markers = block.Markers, .Calls = block.Calls, .Stops = block.Stops, .Truths = block.Truths, .LabelCount = block.LabelCount }, .Kept = planned->Kept, .Tested = 0, .Made = static_cast<std::uint32_t>(planned->Wanted.size()) };
        settled.Code.Instructions.reserve(block.Instructions.size() + planned->Wanted.size() * 2);
        Builder out(settled.Code);
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const Instruction& instruction = block.Instructions[index];
            if (!planned->Tested[index])
            {
                settled.Code.Instructions.push_back(instruction);
            }
            else
            {
                // The value is a truth's by now: the block's own, or one made where the
                // flags register is left, which is before any read of it.
                const Source from = sourceOf(settled.Code.Truths, host, instruction.FlagsRead, instruction.FlagCondition);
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
            if (instruction.Kind != InstructionKind::Host || instruction.FlagsWritten == NoRegister)
            {
                continue;
            }
            // The values wanted of the flags as this instruction leaves them, made while
            // they stand: what makes one leaves them for the next, and for whatever of
            // the block's own reads them here.
            for (const Truth& wanted : planned->Wanted)
            {
                if (wanted.Flags == instruction.FlagsWritten)
                {
                    const std::uint32_t value = out.add(bil::Type::I1);
                    host.MakeValue(out, value, wanted.Condition, NoRegister, instruction.Operation);
                    out.truth(wanted.Flags, wanted.Condition, value);
                }
            }
        }
        return settled;
    }
}
