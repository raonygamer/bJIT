#include "magnum/Counters.hpp"

#include <bjit/Magnum.hpp>

#include <atomic>

namespace bjit::magnum
{
    namespace
    {
        std::atomic<Mode> CurrentMode = Mode::AtTranslation; ///< What GetMode() returns.
        std::atomic<std::uint64_t> T1Changes = 0;            ///< Statistics::T1Changes.
        std::atomic<std::uint64_t> StashedStores = 0;        ///< Statistics::StashedStores.
        std::atomic<std::uint64_t> RebuiltLoads = 0;         ///< Statistics::RebuiltLoads.
        std::atomic<std::uint64_t> ReoptimizedBlocks = 0;    ///< Statistics::ReoptimizedBlocks.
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
            .T1Changes = T1Changes.load(std::memory_order_relaxed),
            .StashedStores = StashedStores.load(std::memory_order_relaxed),
            .RebuiltLoads = RebuiltLoads.load(std::memory_order_relaxed),
            .ReoptimizedBlocks = ReoptimizedBlocks.load(std::memory_order_relaxed),
        };
    }

    void CountReoptimized() noexcept
    {
        ReoptimizedBlocks.fetch_add(1, std::memory_order_relaxed);
    }

    void CountRewrites(std::uint64_t t1Changes, std::uint64_t stashedStores, std::uint64_t rebuiltLoads) noexcept
    {
        if (t1Changes == 0 && stashedStores == 0 && rebuiltLoads == 0)
        {
            return;
        }
        T1Changes.fetch_add(t1Changes, std::memory_order_relaxed);
        StashedStores.fetch_add(stashedStores, std::memory_order_relaxed);
        RebuiltLoads.fetch_add(rebuiltLoads, std::memory_order_relaxed);
    }
}
