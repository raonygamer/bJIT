#pragma once

#include <bjit/Export.hpp>

#include <cstdint>

/// @file
/// Magnum, bJIT's optimizer: what makes a block run faster on the host without changing what
/// the guest sees, and nothing else. It owns when blocks are optimized, as they are first
/// translated or again in the background once they are entered often, and the rewrites of
/// the translator's code, in two stages that the log names:
///
/// - Magnum T1 rewrites a block's i386 into i386 that does the same faster, before it is
///   lowered. It runs no pass yet: one joins once it is measured to pay for itself.
/// - Magnum T2 plans how the backend lowers the i386 T1 left for the host. Its rewrite
///   repairs store forwarding on the guest's stack. Code built for the console's CPU often
///   writes a vector's lanes to the stack one at a time and reads them back with one 16-byte
///   load, which the host cannot forward from the narrower stores and stalls on until they
///   reach the cache. The rewrite keeps the stores, also copies each stored value into a host
///   register the guest does not have, and builds the load's value from those registers,
///   reading from memory only the lanes the block did not store.
namespace bjit::magnum
{
    /// When blocks are optimized, for the whole process.
    enum class Mode
    {
        /// Blocks are translated as they are.
        Off,
        /// Blocks are optimized with both stages when they are first translated. The default.
        AtTranslation,
        /// Blocks are translated as they are and count how often they are entered; a thread of
        /// the guest::Machine's translates the hot ones again, optimized, and puts them in
        /// place of the first translations while the guest runs. The log names it Magnum
        /// background.
        ///
        /// @note Takes effect for a guest::Machine whose guest starts with it set.
        InBackground
    };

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
        /// Stack loads Magnum T2 built from those registers.
        std::uint64_t RebuiltLoads = 0;
        /// Hot blocks translated again, optimized, in place of their first translations.
        std::uint64_t ReoptimizedBlocks = 0;
    };

    /// @return The rewrites counted so far, for the whole process.
    BJIT_API Statistics GetStatistics() noexcept;
}
