#include "magnum/Counters.hpp"

#include <bjit/Magnum.hpp>

#include <atomic>

namespace bjit::magnum
{
    namespace
    {
        std::atomic<Mode> CurrentMode = Mode::AtTranslation;
        std::atomic<std::uint64_t> StashedStores = 0;
        std::atomic<std::uint64_t> RebuiltLoads = 0;
        std::atomic<std::uint64_t> ReoptimizedBlocks = 0;
    }

    void SetMode(Mode mode) noexcept
    {
        CurrentMode.store(mode, std::memory_order_relaxed);
    }

    Mode GetMode() noexcept
    {
        return CurrentMode.load(std::memory_order_relaxed);
    }

    Statistics GetStatistics() noexcept
    {
        return {
            .StashedStores = StashedStores.load(std::memory_order_relaxed),
            .RebuiltLoads = RebuiltLoads.load(std::memory_order_relaxed),
            .ReoptimizedBlocks = ReoptimizedBlocks.load(std::memory_order_relaxed),
        };
    }

    void CountReoptimized() noexcept
    {
        ReoptimizedBlocks.fetch_add(1, std::memory_order_relaxed);
    }

    void CountRewrites(std::uint64_t stashedStores, std::uint64_t rebuiltLoads) noexcept
    {
        StashedStores.fetch_add(stashedStores, std::memory_order_relaxed);
        RebuiltLoads.fetch_add(rebuiltLoads, std::memory_order_relaxed);
    }
}
