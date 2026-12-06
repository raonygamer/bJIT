#include "magnum/Counters.hpp"

#include <bjit/Magnum.hpp>

#include <atomic>

namespace bjit::magnum
{
    namespace
    {
        std::atomic<Mode> s_Mode = Mode::AtTranslation;
        std::atomic<std::uint64_t> s_StashedStores = 0;
        std::atomic<std::uint64_t> s_RebuiltLoads = 0;
        std::atomic<std::uint64_t> s_ReoptimizedBlocks = 0;
    }

    void setMode(Mode mode) noexcept
    {
        s_Mode.store(mode, std::memory_order_relaxed);
    }

    Mode mode() noexcept
    {
        return s_Mode.load(std::memory_order_relaxed);
    }

    Statistics statistics() noexcept
    {
        return {
            .StashedStores = s_StashedStores.load(std::memory_order_relaxed),
            .RebuiltLoads = s_RebuiltLoads.load(std::memory_order_relaxed),
            .ReoptimizedBlocks = s_ReoptimizedBlocks.load(std::memory_order_relaxed),
        };
    }

    void countReoptimized() noexcept
    {
        s_ReoptimizedBlocks.fetch_add(1, std::memory_order_relaxed);
    }

    void countRewrites(std::uint64_t stashedStores, std::uint64_t rebuiltLoads) noexcept
    {
        s_StashedStores.fetch_add(stashedStores, std::memory_order_relaxed);
        s_RebuiltLoads.fetch_add(rebuiltLoads, std::memory_order_relaxed);
    }
}
