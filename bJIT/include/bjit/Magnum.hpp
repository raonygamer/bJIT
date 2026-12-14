#pragma once

#include <bjit/Export.hpp>

#include <cstdint>

/// @file
/// Magnum, bJIT's optimizer: what makes a block run faster on the host without changing what
/// the guest sees, and nothing else. It owns whether blocks are optimized as they are translated,
/// and the rewrites of the translator's code, in two stages that the log names:
///
/// - Magnum T1 rewrites a block's i386 into i386 that does the same faster, before it is
///   lowered. A stack argument loaded just before an AND that masks off its upper
///   half can be read as a word, preserving the AND and its flags.
/// - Magnum T2 plans how the backend lowers the i386 T1 left for the host. Its rewrite
///   repairs store forwarding on the guest's stack. Code built for the console's CPU often
///   writes a vector's lanes to the stack one at a time and reads them back with one 16-byte
///   load, which the host cannot forward from the narrower stores and stalls on until they
///   reach the cache. The rewrite keeps every store and holds each value in a host
///   register the guest does not have, and builds the load's value from those registers,
///   reading from memory only the lanes the block did not store.
namespace bjit::magnum
{
    /// When blocks are optimized, for the whole process.
    enum class Mode
    {
        /// Blocks are translated as they are.
        Off,
        /// Blocks are optimized with both stages as they are translated. The default.
        AtTranslation,
        /// Only rewrite guest instructions.
        T1Only,
        /// Only optimize lowering to the host.
        T2Only
    };

    /// @param mode Choice for new translations.
    /// @return Whether guest rewrites are enabled.
    constexpr bool UsesT1(Mode mode) noexcept
    {
        return mode == Mode::T1Only || mode == Mode::AtTranslation;
    }

    /// @param mode Choice for new translations.
    /// @return Whether host rewrites are enabled.
    constexpr bool UsesT2(Mode mode) noexcept
    {
        return mode == Mode::T2Only || mode == Mode::AtTranslation;
    }

    /// Chooses how translations made from now on are optimized, for the whole process.
    ///
    /// @param mode The mode for translations made from now on.
    BJIT_API void SetMode(Mode mode) noexcept;
    /// @return How translations made from now on are optimized.
    BJIT_API Mode GetMode() noexcept;

    /// What the translations made so far were given, for the whole process.
    struct Statistics
    {
        /// Guest instructions Magnum T1 removed, made or replaced.
        std::uint64_t T1Changes = 0;
        /// Stack stores whose value Magnum T2 also kept in a register.
        std::uint64_t StashedStores = 0;
        /// Stack loads Magnum T2 rebuilt or reused from unchanged registers.
        std::uint64_t RebuiltLoads = 0;
        /// Moves of ESP Magnum T2 merged into others: pushes, pops and direct calls in a row
        /// move it once.
        std::uint64_t MergedStackMoves = 0;
    };

    /// @return The rewrites counted so far, for the whole process.
    BJIT_API Statistics GetStatistics() noexcept;
}
