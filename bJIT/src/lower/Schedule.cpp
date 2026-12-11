#include "lower/Schedule.hpp"

#include "lower/Dependence.hpp"

#include <algorithm>
#include <cstddef>
#include <queue>
#include <utility>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        constexpr std::string_view Stage = "schedule";
        constexpr std::uint32_t NoGroup = UINT32_MAX;

        // The flags register the host's flags must still be where the group starts, for
        // the reads of the instructions from there on that name one to be of the flags
        // themselves: that of the first such read no instruction of the group writes the
        // flags before, or else after, the one wanted where the group ends. None where an
        // instruction of the group writes the flags first, or has its own way with them.
        std::uint32_t wantedBefore(const Block& block, const Host& host, std::uint32_t first, std::uint32_t end, std::uint32_t after)
        {
            for (std::uint32_t index = first; index < end; index++)
            {
                const Instruction& instruction = block.Instructions[index];
                if (instruction.FlagsRead != NoRegister)
                {
                    return instruction.FlagsRead;
                }
                // A copy leaves the flags, but one of the flags themselves.
                const auto isFlags = [](const Operand& operand)
                {
                    return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::Flags;
                };
                if (instruction.Kind == InstructionKind::Copy && !isFlags(instruction.Operands[0]) && !isFlags(instruction.Operands[1]))
                {
                    continue;
                }
                if (instruction.Kind != InstructionKind::Host || writesFlags(host.Instructions[instruction.Code].Flags))
                {
                    return NoRegister;
                }
            }
            return after;
        }

        // The groups in their new order: chosen from the last to the first, each once
        // every group that depends on it is placed. The one that leaves the flags register
        // wanted where the placed ones start goes next where it can; else the last in the
        // block's own order, which with nothing wanted is that order.
        std::vector<std::uint32_t> order(const Block& block, const Host& host, const Dependence& dependence)
        {
            const std::uint32_t count = dependence.groupCount();
            // How many groups not yet placed depend on each, and the group that leaves
            // each flags register.
            std::vector<std::uint32_t> waiting(count, 0);
            std::vector<std::uint32_t> leaverOf(block.Registers.size(), NoGroup);
            for (std::uint32_t group = 0; group < count; group++)
            {
                for (const std::uint32_t earlier : dependence.earlierOf(group))
                {
                    waiting[earlier]++;
                }
                for (std::uint32_t index = dependence.Starts[group]; index < dependence.Starts[group + 1]; index++)
                {
                    if (const std::uint32_t left = block.Instructions[index].FlagsWritten; left != NoRegister)
                    {
                        leaverOf[left] = group;
                    }
                }
            }
            std::priority_queue<std::uint32_t> ready;
            std::vector<bool> placed(count, false);
            for (std::uint32_t group = 0; group < count; group++)
            {
                if (waiting[group] == 0)
                {
                    ready.push(group);
                }
            }
            std::vector<std::uint32_t> chosen;
            chosen.reserve(count);
            std::uint32_t wanted = NoRegister;
            while (chosen.size() < count)
            {
                std::uint32_t next = NoGroup;
                if (wanted != NoRegister && leaverOf[wanted] != NoGroup && !placed[leaverOf[wanted]] && waiting[leaverOf[wanted]] == 0)
                {
                    next = leaverOf[wanted];
                }
                else
                {
                    // One the flags' leaver went ahead of is still in the queue.
                    while (!ready.empty() && placed[ready.top()])
                    {
                        ready.pop();
                    }
                    if (ready.empty())
                    {
                        break;
                    }
                    next = ready.top();
                    ready.pop();
                }
                placed[next] = true;
                chosen.push_back(next);
                wanted = wantedBefore(block, host, dependence.Starts[next], dependence.Starts[next + 1], wanted);
                for (const std::uint32_t earlier : dependence.earlierOf(next))
                {
                    if (--waiting[earlier] == 0)
                    {
                        ready.push(earlier);
                    }
                }
            }
            std::ranges::reverse(chosen);
            return chosen;
        }
    }

    std::expected<Scheduled, Failure> schedule(Block block, const Host& host, bool reordered)
    {
        const Dependence dependence = lower::dependence(block, host);
        const std::uint32_t count = dependence.groupCount();
        if (!reordered)
        {
            return Scheduled{ .Code = std::move(block), .Groups = count, .Moved = 0 };
        }
        const std::vector<std::uint32_t> chosen = order(block, host, dependence);
        if (!holds(dependence, chosen))
        {
            return std::unexpected(Failure{ .Stage = Stage, .Operation = NoOperation, .Form = {}, .Reason = "the order made does not hold by the block's dependence" });
        }
        // The block's own order: nothing moves, and the block stays as it is.
        bool unmoved = true;
        for (std::uint32_t place = 0; unmoved && place < count; place++)
        {
            unmoved = chosen[place] == place;
        }
        if (unmoved)
        {
            return Scheduled{ .Code = std::move(block), .Groups = count, .Moved = 0 };
        }
        Scheduled scheduled{ .Code = { .Start = block.Start, .Registers = std::move(block.Registers), .Instructions = {}, .Markers = std::move(block.Markers), .Calls = std::move(block.Calls), .Stops = std::move(block.Stops), .Truths = std::move(block.Truths), .LabelCount = block.LabelCount }, .Groups = count, .Moved = 0 };
        scheduled.Code.Instructions.reserve(block.Instructions.size());
        for (std::uint32_t place = 0; place < count; place++)
        {
            const std::uint32_t group = chosen[place];
            scheduled.Moved += group != place ? 1 : 0;
            const auto first = block.Instructions.begin() + dependence.Starts[group];
            const auto end = block.Instructions.begin() + dependence.Starts[group + 1];
            scheduled.Code.Instructions.insert(scheduled.Code.Instructions.end(), first, end);
        }
        return scheduled;
    }
}
