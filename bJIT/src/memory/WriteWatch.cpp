#include "memory/WriteWatch.hpp"

#include <array>
#include <atomic>
#include <cstring>
#include <format>

namespace bjit
{
    alignas(64) GuestWrites::Map GuestWrites::s_Marks;

    namespace
    {
        constexpr std::uint32_t s_PageSize = std::uint32_t{ 1 } << GuestWrites::PageShift;

        // The views of a reservation's range: its own addresses, and its mirror's.
        std::array<Address, 2> viewsOf(const AddressReservation& reservation, Address start)
        {
            return { start, reservation.mirror() ? start - reservation.base() + reservation.mirror() : Address(0) };
        }

        // The pages of [start, start + size), first to last, both included.
        std::pair<std::size_t, std::size_t> pagesOf(Address start, std::size_t size)
        {
            return { start >> GuestWrites::PageShift, static_cast<std::size_t>((std::uint64_t(start) + size - 1) >> GuestWrites::PageShift) };
        }
    }

    void WriteWatch::track(AddressReservation& reservation, Address start, std::size_t size) noexcept
    {
        for (const Address view : viewsOf(reservation, start))
        {
            if (!view || size == 0)
            {
                continue;
            }
            const auto [first, last] = pagesOf(view, size);
            for (std::size_t page = first; page <= last; page++)
            {
                std::atomic_ref(GuestWrites::s_Marks.Pages[page]).store(0, std::memory_order_relaxed);
            }
        }
        reservation.setTracked();
    }

    Result<void> WriteWatch::take(const AddressReservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written)
    {
        if (!reservation.tracked())
        {
            return fail(ErrorCode::Unsupported, std::format("writes to {:#x}+{:#x} are not tracked", start, size));
        }
        if (size == 0)
        {
            return {};
        }
        for (const Address view : viewsOf(reservation, start))
        {
            if (!view)
            {
                continue;
            }
            const auto [first, last] = pagesOf(view, size);
            // Reported at the reservation's own addresses, whichever view was written, with
            // runs of pages as one range.
            const auto report = [&](std::size_t page)
            {
                const Address at = static_cast<Address>((page << GuestWrites::PageShift) - view + start);
                if (!written.empty() && written.back().Start + written.back().Size == at)
                {
                    written.back().Size += s_PageSize;
                }
                else
                {
                    written.push_back({ at, s_PageSize });
                }
            };
            for (std::size_t page = first; page <= last; page++)
            {
                std::atomic_ref mark(GuestWrites::s_Marks.Pages[page]);
                // Acquire: what the write wrote before marking is seen once its mark is.
                if (mark.load(std::memory_order_relaxed) != 0 && mark.exchange(0, std::memory_order_acquire) != 0)
                {
                    report(page);
                }
            }
        }
        return {};
    }

    void WriteWatch::noteChanged(Address start, std::size_t size) noexcept
    {
        GuestWrites::note(start, static_cast<std::uint32_t>(size));
    }

    std::uintptr_t WriteWatch::marks() noexcept
    {
        return reinterpret_cast<std::uintptr_t>(GuestWrites::s_Marks.Pages);
    }
}
