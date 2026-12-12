#include "magnum/EntryCounterTable.hpp"

#include <bjit/guest/Memory.hpp>

#include <atomic>
#include <cstddef>
#include <limits>

namespace bjit::magnum
{
    namespace
    {
        /// The counters, one per slot.
        alignas(64) std::uint32_t Counts[EntryCounterTable::Capacity];
        /// Slots taken so far: the next free one, or Capacity or more once all are.
        std::atomic<std::uint32_t> Taken = 0;
    }

    void EntryCounterTable::Reset() noexcept
    {
        for (std::uint32_t& count : Counts)
        {
            std::atomic_ref(count).store(0, std::memory_order_relaxed);
        }
        Taken.store(0, std::memory_order_relaxed);
    }

    std::optional<EntryCounter> EntryCounterTable::Take() noexcept
    {
        const std::uint32_t slot = Taken.fetch_add(1, std::memory_order_relaxed);
        if (slot >= Capacity)
        {
            Taken.store(Capacity, std::memory_order_relaxed);
            return std::nullopt;
        }
        const std::ptrdiff_t displacement = reinterpret_cast<const std::byte*>(&Counts[slot]) - reinterpret_cast<const std::byte*>(guest::WriteMarks::Marks.Pages);
        if (displacement < std::numeric_limits<std::int32_t>::min() || displacement > std::numeric_limits<std::int32_t>::max())
        {
            return std::nullopt;
        }
        return EntryCounter{ slot, static_cast<std::int32_t>(displacement) };
    }

    std::uint32_t EntryCounterTable::Read(std::uint32_t slot) noexcept
    {
        return std::atomic_ref(Counts[slot]).load(std::memory_order_relaxed);
    }
}
