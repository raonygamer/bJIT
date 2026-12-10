#pragma once

#include <bjit/Export.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace bjit
{
    // A part of translating a block, timed apart from the others: what the translator's
    // time goes to. A block takes some of them, by how it is translated.
    enum class TranslationStage : std::uint32_t
    {
        // The guest's instructions decoded.
        Decode,
        // Lifted to bIL.
        Lift,
        // Magnum's passes over the bIL.
        Optimize,
        // Prepared for the interpreter, which a lowered block's generic forms call.
        Prepare,
        // Whether the block computes on the guest's x87 stack in the host's.
        Residence,
        // Operations expanded for a host without their instructions.
        Expand,
        // The lowering's stages; see docs/lowering.md.
        Cover,
        Schedule,
        Settle,
        FloatControl,
        Placement,
        Stacking,
        // The lowering's checks of what each of its stages left.
        Verify,
        // Host code encoded from the lowering.
        Encode,
        // Host code from the guest's instructions, by the direct translator.
        Reencode,
        // The host code placed where it runs.
        Place,
    };

    inline constexpr std::size_t TranslationStageCount = static_cast<std::size_t>(TranslationStage::Place) + 1;

    // The stage's name, as the log has it: "decode", "lift", "magnum" and so on.
    BJIT_API std::string_view translationStageName(TranslationStage stage) noexcept;

    // What every thread of the process translated, from its start: the blocks translated,
    // lowered or lifted, the bytes of the guest's instructions they are of, and the time
    // spent on them, whole and in each stage. What no stage covers is the whole's rest.
    struct TranslationThroughput
    {
        std::uint64_t Blocks = 0;
        std::uint64_t GuestBytes = 0;
        std::uint64_t Nanoseconds = 0;
        std::array<std::uint64_t, TranslationStageCount> StageNanoseconds{};
    };

    // Each thread counts what it translates in counters of its own, at a clock read for each
    // stage: a fraction of a percent of the translation's time, nothing in translated code.
    // LogCategory::Throughput has a line of what was translated since the last one, at most
    // once a second.
    BJIT_API TranslationThroughput translationThroughput();
}
