#include "guest/Memory.hpp"

#include <algorithm>
#include <format>

namespace bjit::guest
{
    namespace
    {
        /// Rounds a value up to a multiple of a step.
        ///
        /// @param value The value.
        /// @param step The step, not zero.
        /// @return The smallest multiple of @p step not below @p value.
        std::size_t RoundUp(std::uint64_t value, std::size_t step)
        {
            return static_cast<std::size_t>((value + step - 1) / step * step);
        }
    }

    Result<Address> Memory::Reserve(Address low, Address high, std::uint32_t size)
    {
        if (size == 0 || low >= high)
        {
            return Fail(ErrorCode::InvalidArgument, std::format("cannot reserve {:#x} bytes within {:#x}-{:#x}", size, low, high));
        }
        return Keep(Reservation::ReserveWithin(low, high, RoundUp(size, Reservation::GetGranularity())));
    }

    Result<Address> Memory::ReserveAt(Address base, std::uint32_t size)
    {
        if (size == 0 || base % Reservation::GetGranularity() != 0 || std::uint64_t(base) + size > 0x100000000)
        {
            return Fail(ErrorCode::InvalidArgument, std::format("cannot reserve {:#x}+{:#x}", base, size));
        }
        return Keep(Reservation::Reserve(base, RoundUp(size, Reservation::GetGranularity())));
    }

    Result<Address> Memory::ReserveMirroredAt(Address base, Address mirror, std::uint32_t size)
    {
        const std::size_t rounded = RoundUp(size, Reservation::GetGranularity());
        if (size == 0 || std::uint64_t(base) + rounded > 0x100000000 || std::uint64_t(mirror) + rounded > 0x100000000)
        {
            return Fail(ErrorCode::InvalidArgument, std::format("cannot mirror {:#x}+{:#x} at {:#x}", base, size, mirror));
        }
        auto tracked = Keep(Reservation::ReserveMirrored(base, mirror, rounded));
        if (tracked)
        {
            std::scoped_lock lock(mutex);
            mirrors.emplace(mirror, base);
        }
        return tracked;
    }

    Result<Address> Memory::Keep(Result<Reservation> reservation)
    {
        if (!reservation)
        {
            return std::unexpected(std::move(reservation.error()));
        }
        const Address base = reservation->GetBase();
        std::scoped_lock lock(mutex);
        reservations.emplace(base, std::move(*reservation));
        return base;
    }

    Result<std::pair<Reservation*, Memory::PageRange>> Memory::Locate(Address address, std::uint32_t size)
    {
        // An address in a mirror stands for the same page of the range it mirrors.
        if (auto mirror = mirrors.upper_bound(address); mirror != mirrors.begin())
        {
            --mirror;
            const auto reservation = reservations.find(mirror->second);
            if (reservation != reservations.end() && address - mirror->first < reservation->second.GetSize())
            {
                address = address - mirror->first + mirror->second;
            }
        }
        const Address start = address / PageSize * PageSize;
        const std::uint64_t end = RoundUp(std::uint64_t(address) + size, PageSize);
        auto it = reservations.upper_bound(address);
        if (size == 0 || it == reservations.begin())
        {
            return Fail(ErrorCode::NotFound, std::format("{:#x}+{:#x} is not reserved", address, size));
        }
        Reservation& reservation = (--it)->second;
        if (end > std::uint64_t(reservation.GetBase()) + reservation.GetSize())
        {
            return Fail(ErrorCode::NotFound, std::format("{:#x}+{:#x} is not within one reservation", address, size));
        }
        return std::pair{ &reservation, PageRange{ start, static_cast<std::size_t>(end - start) } };
    }

    bool Memory::Read(Address address, std::span<std::byte> bytes)
    {
        std::scoped_lock lock(mutex);
        auto located = Locate(address, static_cast<std::uint32_t>(bytes.size()));
        return located && located->first->Read(address, bytes);
    }

    Result<void> Memory::Commit(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(mutex);
        auto located = Locate(address, size);
        if (!located)
        {
            return std::unexpected(std::move(located.error()));
        }
        const auto [reservation, pages] = *located;
        auto committed = reservation->Commit(pages.Start, pages.Size);
        if (committed && reservation->IsTracked())
        {
            WriteWatch::NoteChanged(pages.Start, pages.Size);
        }
        return committed;
    }

    Result<void> Memory::Decommit(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(mutex);
        auto located = Locate(address, size);
        if (!located)
        {
            return std::unexpected(std::move(located.error()));
        }
        const auto [reservation, pages] = *located;
        reservation->Decommit(pages.Start, pages.Size);
        if (reservation->IsTracked())
        {
            WriteWatch::NoteChanged(pages.Start, pages.Size);
        }
        return {};
    }

    Result<void> Memory::Release(Address base)
    {
        Reservation released;
        std::scoped_lock lock(mutex);
        const auto it = reservations.find(base);
        if (it == reservations.end())
        {
            return Fail(ErrorCode::NotFound, std::format("no reservation starts at {:#x}", base));
        }
        if (lastPart == &it->second)
        {
            lastPart = nullptr;
        }
        released = std::move(it->second);
        reservations.erase(it);
        if (released.GetMirror())
        {
            mirrors.erase(released.GetMirror());
        }
        return {};
    }

    template <typename Visit>
    Result<void> Memory::ForEachPart(Address address, std::uint32_t size, Visit&& visit)
    {
        const std::uint64_t start = address / PageSize * PageSize;
        const std::uint64_t end = RoundUp(std::uint64_t(address) + size, PageSize);
        // A range wholly within one reservation's own view cannot intersect any other view.
        // The visitor still checks writes through both mappings.
        if (lastPart && start < end && start >= lastPart->GetBase() && end - lastPart->GetBase() <= lastPart->GetSize())
        {
            return visit(*lastPart, static_cast<Address>(start), static_cast<std::size_t>(end - start), static_cast<Address>(start));
        }
        // Ranges at base addresses, then in mirrors, each map ordered by address.
        const auto parts = [&](auto& map, auto&& baseOf) -> Result<void>
        {
            auto it = map.upper_bound(static_cast<Address>(start));
            if (it != map.begin())
            {
                --it;
            }
            for (; it != map.end() && it->first < end; ++it)
            {
                const auto [reservation, base] = baseOf(*it);
                if (!reservation)
                {
                    continue;
                }
                const std::uint64_t from = std::max<std::uint64_t>(start, it->first);
                const std::uint64_t to = std::min<std::uint64_t>(end, std::uint64_t(it->first) + reservation->GetSize());
                if (from >= to)
                {
                    continue;
                }
                lastPart = reservation;
                const Address at = static_cast<Address>(from - it->first + base);
                if (auto visited = visit(*reservation, at, static_cast<std::size_t>(to - from), static_cast<Address>(from)); !visited)
                {
                    return visited;
                }
            }
            return {};
        };
        if (auto visited = parts(reservations, [](auto& entry)
        {
            return std::pair{ &entry.second, entry.second.GetBase() };
        });
            !visited)
        {
            return visited;
        }
        return parts(mirrors, [this](const auto& entry)
        {
            const auto reservation = reservations.find(entry.second);
            return reservation != reservations.end() ? std::pair{ &reservation->second, entry.second } : std::pair<Reservation*, Address>{ nullptr, 0 };
        });
    }

    Result<void> Memory::TrackWrites(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(mutex);
        bool any = false;
        auto tracked = ForEachPart(address, size, [&](Reservation& reservation, Address start, std::size_t pages, Address) -> Result<void>
        {
            any = true;
            writes.Track(reservation, start, pages);
            return Result<void>();
        });
        if (tracked && !any)
        {
            return Fail(ErrorCode::NotFound, std::format("{:#x}+{:#x} is not reserved", address, size));
        }
        return tracked;
    }

    Result<void> Memory::TakeWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written)
    {
        std::scoped_lock lock(mutex);
        return ForEachPart(address, size, [&](Reservation& reservation, Address start, std::size_t pages, Address view) -> Result<void>
        {
            const std::size_t first = written.size();
            auto taken = writes.Take(reservation, start, pages, written);
            // Reported at the addresses of the view the range names.
            if (view != start)
            {
                for (std::size_t i = first; i < written.size(); i++)
                {
                    written[i].Start = written[i].Start - start + view;
                }
            }
            return taken;
        });
    }
}
