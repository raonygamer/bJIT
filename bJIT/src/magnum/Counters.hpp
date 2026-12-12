#pragma once

#include <cstdint>

namespace bjit::magnum
{
    /// Adds a translation's rewrites to GetStatistics().
    ///
    /// @param t1Changes The instructions Magnum T1 changed.
    /// @param stashedStores The stack stores Magnum T2 also kept in a register.
    /// @param rebuiltLoads The stack loads Magnum T2 built from those registers.
    void CountRewrites(std::uint64_t t1Changes, std::uint64_t stashedStores, std::uint64_t rebuiltLoads) noexcept;
    /// Adds a block the Optimizer put in place of a translation that ran.
    void CountReoptimized() noexcept;
}
