#pragma once

#include "translate/DecodedInstruction.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::magnum
{
    // Repairs store forwarding on the guest's stack within a block: see <bjit/Magnum.hpp>.
    //
    // A 4-byte store to [ESP+d] from an XMM register, a general register or an immediate
    // also copies its value into a stash register, XMM12 to XMM15, which translated code
    // otherwise leaves alone. A 16-byte load of [ESP+d] into an XMM register that overlaps
    // stashed stores only at its lanes is then built from the stash registers, with each
    // lane no stash holds read from memory alone. The stores stay, so memory is always
    // what the guest wrote.
    //
    // A stash holds what its slot holds for as long as the analysis keeps it: until the
    // slot is written otherwise, the block writes memory through anything but ESP, ESP
    // changes, or a watched instruction comes, whose hook may change any of it.
    class StackForwarding
    {
    public:
        static constexpr std::uint8_t StashRegisters = 4;
        // The first stash register, XMM12.
        static constexpr std::uint8_t FirstStash = 12;
        static constexpr std::uint8_t LaneCount = 4;
        static constexpr std::int8_t FromMemory = -1;

        enum class Rewrite : std::uint8_t
        {
            None,
            // After the instruction, its stored value goes to stash register Stash.
            Stash,
            // The instruction's load is built from the stash registers in Lanes.
            Rebuild
        };

        struct Action
        {
            Rewrite Kind = Rewrite::None;
            std::uint8_t Stash = 0;
            // For each lane, the stash register holding it, or FromMemory.
            std::array<std::int8_t, LaneCount> Lanes{ FromMemory, FromMemory, FromMemory, FromMemory };
            // For each lane from a stash register, the instruction that stashed it.
            std::array<std::uint32_t, LaneCount> StashedBy{};
        };

        // An action for each of the block's instructions. Only stores a rebuilt load reads
        // are stashed.
        static std::vector<Action> Plan(std::span<const translate::DecodedInstruction> block);
    };
}
