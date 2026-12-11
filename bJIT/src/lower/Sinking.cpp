#include "lower/Sinking.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        constexpr std::uint32_t Unmoved = UINT32_MAX;

        // Whether a hooked or watched instruction starts after from, up to to: its
        // marker is before its first operation.
        bool seenBetween(std::span<const Marker> markers, Address from, Address to)
        {
            return std::ranges::any_of(markers, [&](const Marker& marker)
            {
                return (marker.Hooked || marker.Watched) && marker.At > from && marker.At <= to;
            });
        }

        bool reads(const bil::Operation& operation, std::uint32_t value)
        {
            const std::uint32_t count = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < count; i++)
            {
                if (operation.Operands[i] == value)
                {
                    return true;
                }
            }
            return false;
        }

        // Whether an operation before the flagsof at index computes what it is of: over
        // its operands, or the result it is of. A host's instruction for it may leave
        // the flags too, kept from there.
        bool madeBefore(const bil::Block& code, std::uint32_t index)
        {
            const bil::Operation& flags = code.Operations[index];
            const bil::FlagsKind kind = bil::kindOf(flags.Auxiliary);
            if (kind == bil::FlagsKind::Logic)
            {
                return flags.Operands[0] < index && code.Operations[flags.Operands[0]].Code != bil::Opcode::Load && bil::operandCount(code.Operations[flags.Operands[0]]) != 0;
            }
            // The operands it is of: one where it steps or negates one, the next the
            // flags before.
            const bool single = kind == bil::FlagsKind::Increment || kind == bil::FlagsKind::Decrement || kind == bil::FlagsKind::Negate;
            const std::uint32_t count = single ? 1 : 2;
            for (std::uint32_t at = 0; at < index; at++)
            {
                const bil::Operation& operation = code.Operations[at];
                if (operation.Code == bil::Opcode::FlagsOf || bil::operandCount(operation) < count)
                {
                    continue;
                }
                bool same = true;
                for (std::uint32_t i = 0; i < count; i++)
                {
                    same = same && operation.Operands[i] == flags.Operands[i];
                }
                if (same)
                {
                    return true;
                }
            }
            return false;
        }

        // Whether operation's instructions may change the host's flags: all but a move
        // of named guest state, a constant, and what only moves bits: a change of width,
        // the low bits of a value, a not, a bitcast.
        bool computes(const bil::Operation& operation)
        {
            const bil::Shape shape = bil::info(operation.Code).Shape;
            if (shape == bil::Shape::GetState || shape == bil::Shape::SetState)
            {
                return false;
            }
            switch (operation.Code)
            {
            case bil::Opcode::Const:
            case bil::Opcode::ZeroExtend:
            case bil::Opcode::SignExtend:
            case bil::Opcode::Truncate:
            case bil::Opcode::Not:
            case bil::Opcode::Bitcast:
                return false;
            case bil::Opcode::Extract:
                return operation.Immediate != 0;
            default:
                return true;
            }
        }

        // Whether the flags computed at value, stored to slot where it is not NoSlot, may
        // move past operation: it only computes, or reads or writes guest state other
        // than slot, which no array holds.
        bool passes(const bil::Operation& operation, std::uint32_t value, std::uint32_t slot)
        {
            if (operation.Code == bil::Opcode::Barrier || reads(operation, value))
            {
                return false;
            }
            const bil::Effects effects = bil::effects(operation.Code);
            if (bil::has(effects, bil::Effect::Leaves) || bil::has(effects, bil::Effect::AccessesMemory))
            {
                return false;
            }
            const bil::Shape shape = bil::info(operation.Code).Shape;
            const bool named = shape == bil::Shape::GetState || shape == bil::Shape::SetState;
            return slot == bil::NoSlot || !named || operation.Immediate != slot;
        }
    }

    std::optional<bil::Block> sink(const bil::Block& code, std::span<const Marker> markers)
    {
        const std::uint32_t count = static_cast<std::uint32_t>(code.Operations.size());
        // Where each moved operation goes: before the operation of that index.
        std::vector<std::uint32_t> before(count, Unmoved);
        bool any = false;
        for (std::uint32_t index = 0; index < count; index++)
        {
            const bil::Operation& operation = code.Operations[index];
            if (operation.Code != bil::Opcode::FlagsOf || madeBefore(code, index))
            {
                continue;
            }
            std::uint32_t last = index;
            std::uint32_t slot = bil::NoSlot;
            if (index + 1 < count)
            {
                const bil::Operation& stored = code.Operations[index + 1];
                if (stored.Code == bil::Opcode::SetState && stored.Operands[0] == index && code.Layout->slot(static_cast<std::uint32_t>(stored.Immediate)).DataType == bil::Type::Flags)
                {
                    last = index + 1;
                    slot = static_cast<std::uint32_t>(stored.Immediate);
                }
            }
            // As far as it may go, and no further than past the last operation that
            // computes: one that moves state or makes a constant leaves the host's flags
            // as they are, and the flags kept by the instruction that computed them.
            std::uint32_t to = last + 1;
            std::uint32_t past = last + 1;
            while (to < count && passes(code.Operations[to], index, slot) && !seenBetween(markers, operation.Source, code.Operations[to].Source))
            {
                if (computes(code.Operations[to]))
                {
                    past = to + 1;
                }
                to++;
            }
            // The terminator reads or leaves: to is an operation of the block. A flagsof
            // that reads the flags, a carry or what it keeps, is made by an instruction
            // that reads them where they are, after its own operation's.
            if (to == count || (code.Operations[to].Code == bil::Opcode::FlagsOf && reads(code.Operations[to], index)))
            {
                continue;
            }
            to = past;
            if (to == last + 1)
            {
                continue;
            }
            for (std::uint32_t moved = index; moved <= last; moved++)
            {
                before[moved] = to;
            }
            any = true;
            index = last;
        }
        if (!any)
        {
            return std::nullopt;
        }
        // The order: at each operation, those moved before it, in the order they were.
        std::vector<std::uint32_t> order;
        order.reserve(count);
        std::vector<std::vector<std::uint32_t>> arriving(count);
        for (std::uint32_t index = 0; index < count; index++)
        {
            if (before[index] != Unmoved)
            {
                arriving[before[index]].push_back(index);
            }
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            order.insert(order.end(), arriving[index].begin(), arriving[index].end());
            if (before[index] == Unmoved)
            {
                order.push_back(index);
            }
        }
        bil::Block out{ .Layout = code.Layout, .Start = code.Start, .Operations = {} };
        out.Operations.reserve(count);
        // Where each of code's values is in the copy.
        std::vector<std::uint32_t> placed(count);
        for (std::uint32_t at = 0; at < count; at++)
        {
            placed[order[at]] = at;
        }
        for (const std::uint32_t index : order)
        {
            bil::Operation& copied = out.Operations.emplace_back(code.Operations[index]);
            const std::uint32_t operands = bil::operandCount(copied);
            for (std::uint32_t i = 0; i < operands; i++)
            {
                copied.Operands[i] = placed[copied.Operands[i]];
            }
        }
        return out;
    }
}
