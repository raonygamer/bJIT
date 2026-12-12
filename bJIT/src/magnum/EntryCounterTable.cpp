#include "magnum/EntryCounterTable.hpp"

#include <bjit/guest/Memory.hpp>

#include <atomic>
#include <cstddef>
#include <limits>

namespace bjit::magnum
{
    namespace
    {
        alignas(64) std::uint32_t s_Counts[EntryCounterTable::Capacity];
        std::atomic<std::uint32_t> s_Taken = 0;
    }

    void EntryCounterTable::reset() noexcept
    {
        for (std::uint32_t& count : s_Counts)
        {
            std::atomic_ref(count).store(0, std::memory_order_relaxed);
        }
        s_Taken.store(0, std::memory_order_relaxed);
    }

    std::optional<EntryCounter> EntryCounterTable::take() noexcept
    {
        const std::uint32_t slot = s_Taken.fetch_add(1, std::memory_order_relaxed);
        if (slot >= Capacity)
        {
            s_Taken.store(Capacity, std::memory_order_relaxed);
            return std::nullopt;
        }
        const std::ptrdiff_t displacement = reinterpret_cast<const std::byte*>(&s_Counts[slot]) - reinterpret_cast<const std::byte*>(guest::WriteMarks::Marks.Pages);
        if (displacement < std::numeric_limits<std::int32_t>::min() || displacement > std::numeric_limits<std::int32_t>::max())
        {
            return std::nullopt;
        }
        return EntryCounter{ slot, static_cast<std::int32_t>(displacement) };
    }

    std::uint32_t EntryCounterTable::read(std::uint32_t slot) noexcept
    {
        return std::atomic_ref(s_Counts[slot]).load(std::memory_order_relaxed);
    }
}
