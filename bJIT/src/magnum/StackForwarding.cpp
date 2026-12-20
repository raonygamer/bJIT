#include "magnum/StackForwarding.hpp"

#include <algorithm>
#include <optional>

namespace bjit::magnum
{
    namespace
    {
        constexpr std::int64_t SlotSize = 4;  ///< Bytes in a stashed store, and in a lane.
        constexpr std::int64_t LoadSize = 16; ///< Bytes in a rebuilt load.

        /// A stack slot a stash register holds.
        struct Slot
        {
            std::int64_t Displacement = 0; ///< The slot's displacement from ESP.
            std::uint32_t StashedBy = 0;   ///< The index of the instruction that stashed it.
            bool Live = false;             ///< Whether the stash register still holds what the slot holds.
        };

        /// The slots the stash registers hold, by stash register.
        using Slots = std::array<Slot, StackForwarding::StashRegisters>;

        /// @param a The start of the first range.
        /// @param aSize The first range's size.
        /// @param b The start of the second range.
        /// @param bSize The second range's size.
        /// @return Whether the two ranges share a byte.
        bool Overlaps(std::int64_t a, std::int64_t aSize, std::int64_t b, std::int64_t bSize)
        {
            return a < b + bSize && b < a + aSize;
        }

        /// @param operand A decoded operand.
        /// @return Whether it is [ESP+d] in the flat segments, SS or DS, with no index.
        bool IsStackOperand(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.type == ZYDIS_MEMOP_TYPE_MEM && operand.mem.base == ZYDIS_REGISTER_ESP && operand.mem.index == ZYDIS_REGISTER_NONE && (operand.mem.segment == ZYDIS_REGISTER_SS || operand.mem.segment == ZYDIS_REGISTER_DS);
        }

        /// @param operand A decoded operand.
        /// @return Whether it is one of the guest's XMM registers, XMM0 to XMM7.
        bool IsGuestXMM(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value >= ZYDIS_REGISTER_XMM0 && operand.reg.value <= ZYDIS_REGISTER_XMM7;
        }

        /// @param operand A decoded operand.
        /// @return Whether it is a 32-bit general register other than ESP.
        bool IsStoredGPR(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value >= ZYDIS_REGISTER_EAX && operand.reg.value <= ZYDIS_REGISTER_EDI && operand.reg.value != ZYDIS_REGISTER_ESP;
        }

        /// @param operand A decoded operand.
        /// @return Whether it writes ESP or any part of it.
        bool WritesStackPointer(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, operand.reg.value) == ZYDIS_REGISTER_RSP;
        }

        /// @param operand A decoded operand.
        /// @return Whether it writes memory.
        bool WritesMemory(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.type == ZYDIS_MEMOP_TYPE_MEM && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
        }

        /// @param decoded A decoded instruction.
        /// @return Whether it has a legacy encoding, not VEX or another, and two visible
        ///         operands.
        bool IsLegacy(const translate::DecodedInstruction& decoded)
        {
            return decoded.Instruction.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY && decoded.Instruction.operand_count_visible == 2;
        }

        /// Finds a 4-byte store to the stack whose value can be stashed: MOVSS or MOVD from a
        /// guest XMM register, or MOV from a general register or an immediate.
        ///
        /// @param decoded A decoded instruction.
        /// @return The displacement of the store's slot, or none where it is not such a store.
        std::optional<std::int64_t> StashableStore(const translate::DecodedInstruction& decoded)
        {
            if (!IsLegacy(decoded))
            {
                return std::nullopt;
            }
            const ZydisDecodedOperand& destination = decoded.Operands[0];
            const ZydisDecodedOperand& source = decoded.Operands[1];
            if (!IsStackOperand(destination) || destination.size != SlotSize * 8)
            {
                return std::nullopt;
            }
            switch (decoded.Instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_MOVSS:
            case ZYDIS_MNEMONIC_MOVD:
                if (!IsGuestXMM(source))
                {
                    return std::nullopt;
                }
                break;
            case ZYDIS_MNEMONIC_MOV:
                if (!IsStoredGPR(source) && source.type != ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    return std::nullopt;
                }
                break;
            default:
                return std::nullopt;
            }
            return destination.mem.disp.value;
        }

        /// Finds a 16-byte load from the stack into a guest XMM register: MOVAPS, MOVUPS,
        /// MOVDQA, MOVDQU or LDDQU.
        ///
        /// @param decoded A decoded instruction.
        /// @return The load's displacement, or none where it is not such a load.
        std::optional<std::int64_t> RebuildableLoad(const translate::DecodedInstruction& decoded)
        {
            if (!IsLegacy(decoded))
            {
                return std::nullopt;
            }
            switch (decoded.Instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_MOVAPS:
            case ZYDIS_MNEMONIC_MOVUPS:
            case ZYDIS_MNEMONIC_MOVDQA:
            case ZYDIS_MNEMONIC_MOVDQU:
            case ZYDIS_MNEMONIC_LDDQU:
                break;
            default:
                return std::nullopt;
            }
            const ZydisDecodedOperand& source = decoded.Operands[1];
            if (!IsGuestXMM(decoded.Operands[0]) || !IsStackOperand(source) || source.size != LoadSize * 8)
            {
                return std::nullopt;
            }
            return source.mem.disp.value;
        }

        /// @param prefix The instructions before the load in this block.
        /// @param load A vector load from the stack.
        /// @return Whether the destination still holds the aligned store to this exact slot.
        /// @note As with stashes, the stack is private to the thread. A scalar
        /// operation keeps the upper lanes intact if its result is stored back
        /// into the low lane before the reload.
        bool CanReuse(std::span<const translate::DecodedInstruction> prefix, const translate::DecodedInstruction& load)
        {
            if (load.Instruction.mnemonic != ZYDIS_MNEMONIC_MOVAPS)
            {
                return false;
            }
            bool lowStored = false;
            for (auto i = prefix.size(); i != 0;)
            {
                const auto& prior = prefix[--i];
                if (prior.IsBarrier() || prior.Ruled || !IsLegacy(prior))
                {
                    return false;
                }
                const auto& destination = prior.Operands[0];
                const auto& source = prior.Operands[1];
                const auto op = prior.Instruction.mnemonic;
                if ((op == ZYDIS_MNEMONIC_MOV || op == ZYDIS_MNEMONIC_LEA) && IsStoredGPR(destination))
                    continue;
                if (lowStored && (op == ZYDIS_MNEMONIC_SQRTSS || op == ZYDIS_MNEMONIC_RSQRTSS) && destination.reg.value == load.Operands[0].reg.value)
                    continue;
                if (op != ZYDIS_MNEMONIC_MOVAPS && op != ZYDIS_MNEMONIC_MOVSS)
                    return false;
                const auto& slot = load.Operands[1].mem;
                if (!IsStackOperand(destination) || !IsGuestXMM(source) || source.reg.value != load.Operands[0].reg.value ||
                    destination.mem.segment != slot.segment || destination.mem.disp.value != slot.disp.value)
                    return false;
                if (op == ZYDIS_MNEMONIC_MOVAPS)
                    return true;
                lowStored = true;
            }
            return false;
        }

        /// Redirects a scalar conversion into its store's stash when no other instruction
        /// observes the low lane. CVTSI2SS leaves the other lanes alone, so leaving the
        /// guest register untouched until its low lane is overwritten preserves them.
        ///
        /// @param block Instructions in execution order.
        /// @param actions The live stashes and their consumers.
        /// @param store Index of a store whose value a later vector load uses.
        void ForwardConversion(std::span<const translate::DecodedInstruction> block, std::span<StackForwarding::Action> actions, std::uint32_t store)
        {
            using Rewrite = StackForwarding::Rewrite;
            if (store == 0 || store + 1 >= block.size() || block[store].Instruction.mnemonic != ZYDIS_MNEMONIC_MOVSS)
            {
                return;
            }
            const ZydisRegister destination = block[store].Operands[1].reg.value;
            const auto& next = block[store + 1];
            if (next.IsBarrier() || next.Ruled || !IsLegacy(next) || !IsGuestXMM(next.Operands[0]) || next.Operands[0].reg.value != destination)
            {
                return;
            }
            const bool reload = next.Instruction.mnemonic == ZYDIS_MNEMONIC_MOVSS && next.Operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY;
            if (!reload && next.Instruction.mnemonic != ZYDIS_MNEMONIC_CVTSI2SS)
            {
                return;
            }
            for (std::uint32_t i = store; i != 0;)
            {
                const auto& candidate = block[--i];
                if (candidate.IsBarrier() || candidate.Ruled || !IsLegacy(candidate))
                {
                    return;
                }
                if (candidate.Instruction.mnemonic == ZYDIS_MNEMONIC_CVTSI2SS)
                {
                    if (candidate.Operands[0].reg.value == destination && IsStoredGPR(candidate.Operands[1]))
                    {
                        actions[i] = { .Kind = Rewrite::Convert, .Stash = actions[store].Stash };
                        actions[store].Kind = Rewrite::StoreConverted;
                    }
                    return;
                }
                // Integer loads may prepare the next lane between conversion and store.
                const auto mnemonic = candidate.Instruction.mnemonic;
                if ((mnemonic != ZYDIS_MNEMONIC_MOV && mnemonic != ZYDIS_MNEMONIC_MOVZX && mnemonic != ZYDIS_MNEMONIC_MOVSX) || !IsStoredGPR(candidate.Operands[0]))
                {
                    return;
                }
            }
        }

        /// Marks every stash register as holding nothing.
        ///
        /// @param slots The stash registers' slots.
        void ForgetAll(Slots& slots)
        {
            for (Slot& slot : slots)
            {
                slot.Live = false;
            }
        }

        /// Marks the stash registers whose slots a write overlaps as holding nothing.
        ///
        /// @param slots The stash registers' slots.
        /// @param displacement The write's displacement from ESP.
        /// @param size The write's size in bytes.
        void ForgetOverlapping(Slots& slots, std::int64_t displacement, std::int64_t size)
        {
            for (Slot& slot : slots)
            {
                if (slot.Live && Overlaps(slot.Displacement, SlotSize, displacement, size))
                {
                    slot.Live = false;
                }
            }
        }

        /// Chooses the stash register for a store.
        ///
        /// @param slots The stash registers' slots.
        /// @param displacement The store's displacement from ESP.
        /// @return The one that holds the slot already, a free one, or the one stashed longest
        ///         ago.
        std::uint8_t StashFor(const Slots& slots, std::int64_t displacement)
        {
            std::optional<std::uint8_t> free;
            std::uint8_t oldest = 0;
            for (std::uint8_t i = 0; i < slots.size(); i++)
            {
                if (!slots[i].Live)
                {
                    free = free.value_or(i);
                    continue;
                }
                if (slots[i].Displacement == displacement)
                {
                    return i;
                }
                if (slots[i].StashedBy < slots[oldest].StashedBy || !slots[oldest].Live)
                {
                    oldest = i;
                }
            }
            return free.value_or(oldest);
        }

        /// Plans the lanes of a load from the stash registers.
        ///
        /// @param slots The stash registers' slots.
        /// @param displacement The load's displacement from ESP.
        /// @return The Rewrite::Rebuild action, or none when no lane is stashed or a stashed slot
        ///         straddles lanes.
        std::optional<StackForwarding::Action> Rebuild(const Slots& slots, std::int64_t displacement)
        {
            StackForwarding::Action action{ .Kind = StackForwarding::Rewrite::Rebuild };
            bool stashed = false;
            for (std::uint8_t lane = 0; lane < StackForwarding::LaneCount; lane++)
            {
                const std::int64_t laneDisplacement = displacement + lane * SlotSize;
                for (std::uint8_t i = 0; i < slots.size(); i++)
                {
                    const Slot& slot = slots[i];
                    if (!slot.Live || !Overlaps(slot.Displacement, SlotSize, laneDisplacement, SlotSize))
                    {
                        continue;
                    }
                    if (slot.Displacement != laneDisplacement)
                    {
                        return std::nullopt;
                    }
                    action.Lanes[lane] = static_cast<std::int8_t>(i);
                    action.StashedBy[lane] = slot.StashedBy;
                    stashed = true;
                }
            }
            if (!stashed)
            {
                return std::nullopt;
            }
            return action;
        }
    }

    std::vector<StackForwarding::Action> StackForwarding::Plan(std::span<const translate::DecodedInstruction> block)
    {
        // Reuse and rebuild both end in a vector load. A scalar-only
        // block needs neither a stash walk nor any per-instruction storage.
        if (std::ranges::none_of(block, [](const auto& ins)
        {
            return RebuildableLoad(ins).has_value();
        }))
            return {};
        std::vector<Action> actions(block.size());
        Slots slots{};
        for (std::uint32_t index = 0; index < block.size(); index++)
        {
            const translate::DecodedInstruction& decoded = block[index];
            // A rule's translation may use the stash registers.
            if (decoded.IsBarrier() || decoded.Ruled)
            {
                ForgetAll(slots);
                continue;
            }
            if (const std::optional<std::int64_t> displacement = StashableStore(decoded))
            {
                const std::uint8_t stash = StashFor(slots, *displacement);
                slots[stash].Live = false;
                ForgetOverlapping(slots, *displacement, SlotSize);
                slots[stash] = { .Displacement = *displacement, .StashedBy = index, .Live = true };
                actions[index] = { .Kind = Rewrite::Stash, .Stash = stash };
                continue;
            }
            if (const std::optional<std::int64_t> displacement = RebuildableLoad(decoded))
            {
                if (CanReuse(block.first(index), decoded))
                {
                    actions[index].Kind = Rewrite::Reuse;
                }
                else if (const std::optional<Action> action = Rebuild(slots, *displacement))
                {
                    actions[index] = *action;
                }
            }
            for (std::uint8_t i = 0; i < decoded.Instruction.operand_count; i++)
            {
                const ZydisDecodedOperand& operand = decoded.Operands[i];
                if (WritesStackPointer(operand))
                {
                    ForgetAll(slots);
                }
                else if (WritesMemory(operand))
                {
                    if (IsStackOperand(operand) && operand.size != 0)
                    {
                        ForgetOverlapping(slots, operand.mem.disp.value, (operand.size + 7) / 8);
                    }
                    else
                    {
                        ForgetAll(slots);
                    }
                }
            }
        }
        // A stash no rebuilt load reads only costs.
        std::vector<bool> read(block.size(), false);
        for (const Action& action : actions)
        {
            if (action.Kind != Rewrite::Rebuild)
            {
                continue;
            }
            for (std::uint8_t lane = 0; lane < LaneCount; lane++)
            {
                if (action.Lanes[lane] != FromMemory)
                {
                    read[action.StashedBy[lane]] = true;
                }
            }
        }
        for (std::uint32_t index = 0; index < actions.size(); index++)
        {
            if (actions[index].Kind == Rewrite::Stash && !read[index])
            {
                actions[index] = {};
            }
            else if (actions[index].Kind == Rewrite::Stash)
            {
                ForwardConversion(block, actions, index);
            }
        }
        return actions;
    }
}
