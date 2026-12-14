#pragma once

#include "translate/DecodedInstruction.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::magnum::amd64
{
    /// Magnum T2's pass for the amd64 backend: repairs store forwarding on the guest's stack
    /// within a block (see `<bjit/Magnum.hpp>`), by planning an action for each instruction,
    /// which the backend (translate/amd64/Translator.cpp) carries out as it lowers the block.
    ///
    /// A 4-byte store to [ESP+d] from an XMM register, a general register or an immediate also
    /// copies its value into a stash register, XMM12 to XMM15, which translated code otherwise
    /// leaves alone. A 16-byte load of [ESP+d] into an XMM register that overlaps stashed
    /// stores only at its lanes is then built from the stash registers, with each lane no
    /// stash holds read from memory alone. The stores stay, so memory is always what the
    /// guest wrote.
    ///
    /// A stash holds what its slot holds for as long as the analysis keeps it: until the slot
    /// is written otherwise, the block writes memory through anything but ESP, ESP changes, a
    /// watched or hooked instruction comes, whose hook may change any of it, or an instruction
    /// a translate::Rule translates comes, whose translation may use the stash registers.
    class StackForwarding
    {
    public:
        static constexpr std::uint8_t StashRegisters = 4; ///< Stash registers there are.
        static constexpr std::uint8_t FirstStash = 12;    ///< The first stash register, XMM12.
        static constexpr std::uint8_t LaneCount = 4;      ///< 4-byte lanes in a 16-byte load.
        static constexpr std::int8_t FromMemory = -1;     ///< A lane no stash register holds.

        /// What the backend does for an instruction besides translating it.
        enum class Rewrite : std::uint8_t
        {
            None, ///< Nothing.
            /// After the instruction, its stored value goes to stash register Action::Stash.
            Stash,
            /// The instruction's load is built from the stash registers in Action::Lanes.
            Rebuild,
            /// The aligned stack load would put the same bits back in the same XMM.
            Reuse,
            /// Convert a scalar directly into the stash register its only consumer uses.
            Convert,
            /// Store the converted low lane from its stash register.
            StoreConverted
        };

        /// The plan for one instruction.
        struct Action
        {
            Rewrite Kind = Rewrite::None; ///< What is done.
            /// For a store or its conversion, the stash register, counted from FirstStash.
            std::uint8_t Stash = 0;
            /// For each lane, the stash register holding it, or FromMemory.
            std::array<std::int8_t, LaneCount> Lanes{ FromMemory, FromMemory, FromMemory, FromMemory };
            /// For each lane from a stash register, the index of the instruction that stashed
            /// it, so that the backend can check that it did stash it.
            std::array<std::uint32_t, LaneCount> StashedBy{};
        };

        /// Plans the rewrites of a block.
        ///
        /// @param block The block's decoded instructions, in order.
        /// @return An action for each of the block's instructions. Only stores a rebuilt load
        ///         reads are stashed.
        static std::vector<Action> Plan(std::span<const translate::DecodedInstruction> block);
    };
}
