#include "lower/Sinking.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        constexpr std::uint32_t Unmoved = UINT32_MAX;
        constexpr std::uint32_t NoReader = UINT32_MAX;

        // A walk's scratch, kept from block to block so that a walk allocates nothing
        // once the thread has walked a block as large.
        struct Scratch
        {
            // The operations by their operand 0, each list in the block's order: the
            // first of each value's, and the next of each operation's.
            std::vector<std::uint32_t> FirstReader;
            std::vector<std::uint32_t> NextReader;
            // Where hooked and watched instructions start, ascending.
            std::vector<Address> Seen;
            std::vector<std::uint32_t> Before;
            std::vector<std::uint32_t> Arrivals;
            std::vector<std::uint32_t> Order;
            std::vector<std::uint32_t> Placed;
        };

        // Where the first hooked or watched instruction after from starts: its marker is
        // before its first operation. None, past every address, where there is none.
        Address seenAfter(std::span<const Address> seen, Address from)
        {
            const auto found = std::ranges::upper_bound(seen, from);
            return found == seen.end() ? ~Address{ 0 } : *found;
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
        bool madeBefore(const bil::Block& code, const Scratch& scratch, std::uint32_t index)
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
            // Among those whose operand 0 is the flags', before them.
            for (std::uint32_t at = scratch.FirstReader[flags.Operands[0]]; at < index; at = scratch.NextReader[at])
            {
                const bil::Operation& operation = code.Operations[at];
                if (operation.Code == bil::Opcode::FlagsOf || bil::operandCount(operation) < count)
                {
                    continue;
                }
                if (count == 1 || operation.Operands[1] == flags.Operands[1])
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
        thread_local Scratch s_Scratch;
        Scratch& scratch = s_Scratch;
        scratch.FirstReader.assign(count, NoReader);
        scratch.NextReader.assign(count, NoReader);
        for (std::uint32_t at = count; at-- > 0;)
        {
            const bil::Operation& operation = code.Operations[at];
            if (bil::operandCount(operation) != 0)
            {
                scratch.NextReader[at] = scratch.FirstReader[operation.Operands[0]];
                scratch.FirstReader[operation.Operands[0]] = at;
            }
        }
        scratch.Seen.clear();
        for (const Marker& marker : markers)
        {
            if (marker.Hooked || marker.Watched)
            {
                scratch.Seen.push_back(marker.At);
            }
        }
        std::ranges::sort(scratch.Seen);
        // Where each moved operation goes: before the operation of that index.
        std::vector<std::uint32_t>& before = scratch.Before;
        before.assign(count, Unmoved);
        bool any = false;
        for (std::uint32_t index = 0; index < count; index++)
        {
            const bil::Operation& operation = code.Operations[index];
            if (operation.Code != bil::Opcode::FlagsOf || madeBefore(code, scratch, index))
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
            const Address seen = seenAfter(scratch.Seen, operation.Source);
            while (to < count && passes(code.Operations[to], index, slot) && code.Operations[to].Source < seen)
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
        // The order: at each operation, those moved before it, in the order they were,
        // then the operation where it stays. By counting each one's arrivals, and where
        // each one's run starts in the order.
        std::vector<std::uint32_t>& arrivals = scratch.Arrivals;
        arrivals.assign(count, 0);
        for (std::uint32_t index = 0; index < count; index++)
        {
            if (before[index] != Unmoved)
            {
                arrivals[before[index]]++;
            }
        }
        std::vector<std::uint32_t>& placed = scratch.Placed;
        placed.resize(count);
        for (std::uint32_t index = 0, next = 0; index < count; index++)
        {
            placed[index] = next;
            next += arrivals[index] + (before[index] == Unmoved ? 1 : 0);
        }
        std::vector<std::uint32_t>& order = scratch.Order;
        order.resize(count);
        for (std::uint32_t index = 0; index < count; index++)
        {
            if (before[index] != Unmoved)
            {
                order[placed[before[index]]++] = index;
            }
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            if (before[index] == Unmoved)
            {
                order[placed[index]] = index;
            }
        }
        bil::Block out{ .Layout = code.Layout, .Start = code.Start, .Operations = {} };
        out.Operations.reserve(count);
        // Where each of code's values is in the copy.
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
