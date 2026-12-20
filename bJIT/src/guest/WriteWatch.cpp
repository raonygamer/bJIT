#include "guest/WriteWatch.hpp"

#include <array>
#include <atomic>
#include <cstring>
#include <format>

namespace bjit::guest
{
    alignas(64) WriteMarks::Map WriteMarks::Marks;

    namespace
    {
        /// Finds where a part of a reservation is seen.
        ///
        /// @param reservation The reservation.
        /// @param start Where the part starts, at its own addresses.
        /// @return @p start, and where the mirror sees it, or 0 where there is no mirror.
        std::array<Address, 2> GetViews(const Reservation& reservation, Address start)
        {
            return { start, reservation.GetMirror() ? start - reservation.GetBase() + reservation.GetMirror() : Address(0) };
        }

        /// Finds the pages a range covers.
        ///
        /// @param start Where the range starts.
        /// @param size Its size, not zero.
        /// @return The first and last page, both included.
        std::pair<std::size_t, std::size_t> GetPages(Address start, std::size_t size)
        {
            return { start >> WriteMarks::PageShift, static_cast<std::size_t>((std::uint64_t(start) + size - 1) >> WriteMarks::PageShift) };
        }
    }

    void WriteWatch::Track(Reservation& reservation, Address start, std::size_t size) noexcept
    {
#if defined(__aarch64__)
        // Track enables Take on the reservation and its mirror. A grouped
        // store spans at most one page, so include the preceding region if
        // its last bytes could straddle the boundary. Never clear a hint
        // while another reservation or cached translation may rely on it.
        for (const Address view : GetViews(reservation, reservation.GetBase()))
        {
            if (!view)
                continue;
            const auto first = (view - 1) >> WriteMarks::RegionShift;
            const auto last = (std::uint64_t(view) + reservation.GetSize() - 1) >> WriteMarks::RegionShift;
            for (auto region = first; region <= last; ++region)
                std::atomic_ref(WriteMarks::Marks.Regions[WriteMarks::RegionCount - 1 - region]).store(1, std::memory_order_release);
        }
#endif
        for (const Address view : GetViews(reservation, start))
        {
            if (!view || size == 0)
            {
                continue;
            }
            const auto [first, last] = GetPages(view, size);
            for (std::size_t page = first; page <= last; page++)
            {
                std::atomic_ref(WriteMarks::Marks.Pages[page]).store(0, std::memory_order_relaxed);
            }
        }
        reservation.SetTracked();
    }

    Result<void> WriteWatch::Take(const Reservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written)
    {
        if (!reservation.IsTracked())
        {
            return Fail(ErrorCode::Unsupported, std::format("writes to {:#x}+{:#x} are not tracked", start, size));
        }
        if (size == 0)
        {
            return {};
        }
        for (const Address view : GetViews(reservation, start))
        {
            if (!view)
            {
                continue;
            }
            const auto [first, last] = GetPages(view, size);
            // Reported at the reservation's own addresses, whichever view was written, with
            // runs of pages as one range.
            const auto report = [&](std::size_t page)
            {
                const Address at = static_cast<Address>((page << WriteMarks::PageShift) - view + start);
                if (!written.empty() && written.back().Start + written.back().Size == at)
                {
                    written.back().Size += PageSize;
                }
                else
                {
                    written.push_back({ at, PageSize });
                }
            };
            for (std::size_t page = first; page <= last; page++)
            {
                std::atomic_ref mark(WriteMarks::Marks.Pages[page]);
                // Acquire: what the write wrote before marking is seen once its mark is.
                if (mark.load(std::memory_order_relaxed) != 0 && mark.exchange(0, std::memory_order_acquire) != 0)
                {
                    report(page);
                }
            }
        }
        return {};
    }

    void WriteWatch::NoteChanged(Address start, std::size_t size) noexcept
    {
        WriteMarks::Note(start, static_cast<std::uint32_t>(size));
    }
}
