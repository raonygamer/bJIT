#pragma once

#include <bjit/guest/Memory.hpp>
#include <bjit/translate/Rule.hpp>

#include <Zydis/Zydis.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

/// Magnum T1, the first of Magnum's two stages: it rewrites a block's i386 into i386 that
/// does the same faster, before Magnum T2 and the backend lower it to the host. T1 knows
/// nothing of the host; T2 (magnum/amd64/) is where host registers and instructions come in.
///
/// The translator runs T1 after translation rules have taken their instructions, so that
/// rules always see the guest's own code, and before the write plan and the flags' liveness
/// are worked out, which then follow T1's output. A pass of T1 keeps:
///
/// - the guest's state exact where something outside the block's own code may see it: where
///   the block leaves, and at each frozen instruction (see IsFrozen). A fault ends the run,
///   so the state a faulting instruction sees may differ from the guest's own;
/// - every store, with the same value, size and address, in the same order: other guest
///   threads and the GPU read memory, and the write marks follow the stores;
/// - each instruction's Address that of a guest instruction it stands for, and its length
///   that of the guest instructions it stands for (see MakeInstruction), so that host code
///   maps back to real guest addresses and GetNextAddress stays the guest's.
///
/// Within those terms a pass may remove, merge or replace instructions.
namespace bjit::magnum
{
    /// A pass of Magnum T1: one rewrite of a block's i386, which RunT1 repeats with the
    /// others until none of them changes anything.
    class GuestPass
    {
    public:
        virtual ~GuestPass() = default;

        /// @return The pass's name, as the log and the dump give it.
        virtual std::string_view GetName() const noexcept = 0;

        /// Rewrites @p block once, within the terms in this file's description.
        ///
        /// @param block The block's instructions, from its entry to the one that ends it.
        /// @return How many instructions it removed, made or replaced: zero where it
        ///         changed nothing.
        virtual std::uint32_t Run(std::vector<translate::DecodedInstruction>& block) const = 0;

    protected:
        GuestPass() = default;
        /// Copies a pass, for the passes that derive from it only.
        GuestPass(const GuestPass&) = default;
        /// @return This pass.
        GuestPass& operator=(const GuestPass&) = default;
    };

    /// What one run of Magnum T1 did to a block.
    struct T1Result
    {
        std::uint32_t Rounds = 0;  ///< How many times the passes ran over the block.
        std::uint32_t Changes = 0; ///< The instructions changed, over all rounds and passes.
        /// Each pass that changed something, with how many instructions it changed.
        std::vector<std::pair<std::string_view, std::uint32_t>> ByPass;
    };

    /// The most rounds RunT1 runs, should passes keep undoing each other's work.
    inline constexpr std::uint32_t MaxT1Rounds = 8;

    /// @return The passes the translator runs as Magnum T1, in order. None yet: the guest's
    ///         compiled code leaves little to rewrite at this level, so a pass joins only once
    ///         it is measured to pay for itself.
    std::span<const GuestPass* const> GetT1Passes() noexcept;

    /// Runs @p passes over @p block, in order, round after round until a round changes
    /// nothing or MaxT1Rounds have run.
    ///
    /// @param block The block's instructions, rewritten in place.
    /// @param passes The passes to run.
    /// @return What the passes did.
    T1Result RunT1(std::vector<translate::DecodedInstruction>& block, std::span<const GuestPass* const> passes);

    /// @param instruction An instruction of a block.
    /// @return Whether T1 must leave @p instruction as it is, with the guest's state exact
    ///         before it: one host code may see the state at (watched or hooked), one a
    ///         translation rule took, or one that ends a block, whose length the address it
    ///         goes on at depends on.
    bool IsFrozen(const translate::DecodedInstruction& instruction) noexcept;

    /// Makes an instruction for a pass of T1, standing for guest instructions that start at
    /// @p address and take @p guestLength bytes.
    ///
    /// @param address The guest address of the first instruction it stands for.
    /// @param guestLength How many bytes of guest code it stands for, which becomes its length.
    /// @param request The instruction, as Zydis encodes it, in 32-bit mode.
    /// @return The instruction, marked Rewritten, or nothing where Zydis cannot encode
    ///         @p request or the result is not one i386 instruction.
    std::optional<translate::DecodedInstruction> MakeInstruction(guest::Address address, std::uint8_t guestLength, const ZydisEncoderRequest& request);

    /// Encodes @p instruction again, for one T1 made, whose bytes are not the guest's.
    ///
    /// @param instruction The instruction.
    /// @param bytes Where its encoding goes.
    /// @return How many bytes of @p bytes it took, or zero where it could not be encoded.
    std::size_t Encode(const translate::DecodedInstruction& instruction, std::span<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes) noexcept;
}
