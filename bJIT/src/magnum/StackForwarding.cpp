#include "magnum/StackForwarding.hpp"

#include <algorithm>
#include <optional>

namespace bjit::magnum
{
    namespace
    {
        constexpr std::int64_t SlotSize = 4;
        constexpr std::int64_t LoadSize = 16;

        // A stack slot a stash register holds.
        struct Slot
        {
            std::int64_t Displacement = 0;
            std::uint32_t StashedBy = 0;
            bool Live = false;
        };

        using Slots = std::array<Slot, StackForwarding::StashRegisters>;

        bool Overlaps(std::int64_t a, std::int64_t aSize, std::int64_t b, std::int64_t bSize)
        {
            return a < b + bSize && b < a + aSize;
        }

        // [ESP+d] in the flat segments, with no index.
        bool IsStackOperand(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.type == ZYDIS_MEMOP_TYPE_MEM && operand.mem.base == ZYDIS_REGISTER_ESP && operand.mem.index == ZYDIS_REGISTER_NONE && (operand.mem.segment == ZYDIS_REGISTER_SS || operand.mem.segment == ZYDIS_REGISTER_DS);
        }

        bool IsGuestXMM(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value >= ZYDIS_REGISTER_XMM0 && operand.reg.value <= ZYDIS_REGISTER_XMM7;
        }

        bool IsStoredGPR(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.reg.value >= ZYDIS_REGISTER_EAX && operand.reg.value <= ZYDIS_REGISTER_EDI && operand.reg.value != ZYDIS_REGISTER_ESP;
        }

        bool WritesStackPointer(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 && ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, operand.reg.value) == ZYDIS_REGISTER_RSP;
        }

        bool WritesMemory(const ZydisDecodedOperand& operand)
        {
            return operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.type == ZYDIS_MEMOP_TYPE_MEM && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
        }

        bool IsLegacy(const translate::DecodedInstruction& decoded)
        {
            return decoded.Instruction.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY && decoded.Instruction.operand_count_visible == 2;
        }

        // The slot of a 4-byte store to the stack whose value can be stashed: MOVSS or MOVD
        // from a guest XMM register, or MOV from a general register or an immediate.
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

        // The displacement of a 16-byte load from the stack into a guest XMM register.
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

        void ForgetAll(Slots& slots)
        {
            for (Slot& slot : slots)
            {
                slot.Live = false;
            }
        }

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

        // The stash register for a store to displacement: the one that holds the slot
        // already, a free one, or the one stashed longest ago.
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

        // The lanes of a load at displacement, or nothing when no lane is stashed or a
        // stashed slot straddles lanes.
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
                if (const std::optional<Action> action = Rebuild(slots, *displacement))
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
        }
        return actions;
    }
}
