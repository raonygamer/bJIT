#include "memory/TitleMemory.hpp"

#include <algorithm>
#include <format>

namespace bjit
{
    namespace
    {
        std::size_t roundUp(std::uint64_t value, std::size_t step)
        {
            return static_cast<std::size_t>((value + step - 1) / step * step);
        }
    }

    Result<Address> TitleMemory::reserve(Address low, Address high, std::uint32_t size)
    {
        if (size == 0 || low >= high)
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot reserve {:#x} bytes within {:#x}-{:#x}", size, low, high));
        }
        return track(AddressReservation::reserveWithin(low, high, roundUp(size, AddressReservation::granularity())));
    }

    Result<Address> TitleMemory::reserveAt(Address base, std::uint32_t size)
    {
        if (size == 0 || base % AddressReservation::granularity() != 0 || std::uint64_t(base) + size > 0x100000000)
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot reserve {:#x}+{:#x}", base, size));
        }
        return track(AddressReservation::reserve(base, roundUp(size, AddressReservation::granularity())));
    }

    Result<Address> TitleMemory::reserveMirroredAt(Address base, Address mirror, std::uint32_t size)
    {
        const std::size_t rounded = roundUp(size, AddressReservation::granularity());
        if (size == 0 || std::uint64_t(base) + rounded > 0x100000000 || std::uint64_t(mirror) + rounded > 0x100000000)
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot mirror {:#x}+{:#x} at {:#x}", base, size, mirror));
        }
        auto tracked = track(AddressReservation::reserveMirrored(base, mirror, rounded));
        if (tracked)
        {
            std::scoped_lock lock(m_Mutex);
            m_Mirrors.emplace(mirror, base);
        }
        return tracked;
    }

    Result<Address> TitleMemory::track(Result<AddressReservation> reservation)
    {
        if (!reservation)
        {
            return std::unexpected(std::move(reservation.error()));
        }
        const Address base = reservation->base();
        std::scoped_lock lock(m_Mutex);
        m_Reservations.emplace(base, std::move(*reservation));
        return base;
    }

    Result<std::pair<AddressReservation*, TitleMemory::PageRange>> TitleMemory::locate(Address address, std::uint32_t size)
    {
        // An address in a mirror stands for the same page of the range it mirrors.
        if (auto mirror = m_Mirrors.upper_bound(address); mirror != m_Mirrors.begin())
        {
            --mirror;
            const auto reservation = m_Reservations.find(mirror->second);
            if (reservation != m_Reservations.end() && address - mirror->first < reservation->second.size())
            {
                address = address - mirror->first + mirror->second;
            }
        }
        const Address start = address / PageSize * PageSize;
        const std::uint64_t end = roundUp(std::uint64_t(address) + size, PageSize);
        auto it = m_Reservations.upper_bound(address);
        if (size == 0 || it == m_Reservations.begin())
        {
            return fail(ErrorCode::NotFound, std::format("{:#x}+{:#x} is not reserved", address, size));
        }
        AddressReservation& reservation = (--it)->second;
        if (end > std::uint64_t(reservation.base()) + reservation.size())
        {
            return fail(ErrorCode::NotFound, std::format("{:#x}+{:#x} is not within one reservation", address, size));
        }
        return std::pair{ &reservation, PageRange{ start, static_cast<std::size_t>(end - start) } };
    }

    Result<void> TitleMemory::commit(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(m_Mutex);
        auto located = locate(address, size);
        if (!located)
        {
            return std::unexpected(std::move(located.error()));
        }
        const auto [reservation, pages] = *located;
        auto committed = reservation->commit(pages.Start, pages.Size);
        if (committed && reservation->tracked())
        {
            m_Writes.noteChanged(*reservation, pages.Start, pages.Size);
        }
        return committed;
    }

    Result<void> TitleMemory::decommit(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(m_Mutex);
        auto located = locate(address, size);
        if (!located)
        {
            return std::unexpected(std::move(located.error()));
        }
        const auto [reservation, pages] = *located;
        reservation->decommit(pages.Start, pages.Size);
        if (reservation->tracked())
        {
            m_Writes.noteChanged(*reservation, pages.Start, pages.Size);
        }
        return {};
    }

    Result<void> TitleMemory::release(Address base)
    {
        AddressReservation released;
        std::scoped_lock lock(m_Mutex);
        const auto it = m_Reservations.find(base);
        if (it == m_Reservations.end())
        {
            return fail(ErrorCode::NotFound, std::format("no reservation starts at {:#x}", base));
        }
        if (it->second.tracked())
        {
            m_Writes.forget(it->second);
        }
        released = std::move(it->second);
        m_Reservations.erase(it);
        if (released.mirror())
        {
            m_Mirrors.erase(released.mirror());
        }
        return {};
    }

    template <typename Visit>
    Result<void> TitleMemory::forEachPart(Address address, std::uint32_t size, Visit&& visit)
    {
        const std::uint64_t start = address / PageSize * PageSize;
        const std::uint64_t end = roundUp(std::uint64_t(address) + size, PageSize);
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
                const std::uint64_t to = std::min<std::uint64_t>(end, std::uint64_t(it->first) + reservation->size());
                if (from >= to)
                {
                    continue;
                }
                const Address at = static_cast<Address>(from - it->first + base);
                if (auto visited = visit(*reservation, at, static_cast<std::size_t>(to - from), static_cast<Address>(from)); !visited)
                {
                    return visited;
                }
            }
            return {};
        };
        if (auto visited = parts(m_Reservations, [](auto& entry)
        {
            return std::pair{ &entry.second, entry.second.base() };
        });
            !visited)
        {
            return visited;
        }
        return parts(m_Mirrors, [this](const auto& entry)
        {
            const auto reservation = m_Reservations.find(entry.second);
            return reservation != m_Reservations.end() ? std::pair{ &reservation->second, entry.second } : std::pair<AddressReservation*, Address>{ nullptr, 0 };
        });
    }

    Result<void> TitleMemory::trackWrites(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(m_Mutex);
        bool any = false;
        auto tracked = forEachPart(address, size, [&](AddressReservation& reservation, Address start, std::size_t pages, Address) -> Result<void>
        {
            any = true;
            return m_Writes.track(reservation, start, pages);
        });
        if (tracked && !any)
        {
            return fail(ErrorCode::NotFound, std::format("{:#x}+{:#x} is not reserved", address, size));
        }
        return tracked;
    }

    Result<void> TitleMemory::takeWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written)
    {
        std::scoped_lock lock(m_Mutex);
        return forEachPart(address, size, [&](AddressReservation& reservation, Address start, std::size_t pages, Address view) -> Result<void>
        {
            const std::size_t first = written.size();
            auto taken = m_Writes.take(reservation, start, pages, written);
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
