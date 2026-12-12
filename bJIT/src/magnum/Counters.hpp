#pragma once

#include <cstdint>

namespace bjit::magnum
{
    // Adds a translation's rewrites to statistics().
    void CountRewrites(std::uint64_t stashedStores, std::uint64_t rebuiltLoads) noexcept;
    // Adds a block the optimizer put in place of a translation that ran.
    void CountReoptimized() noexcept;
}
