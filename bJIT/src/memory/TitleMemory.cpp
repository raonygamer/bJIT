#include "memory/TitleMemory.hpp"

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

    Result<void> TitleMemory::trackWrites(Address address, std::uint32_t size)
    {
        std::scoped_lock lock(m_Mutex);
        auto located = locate(address, size);
        if (!located)
        {
            return std::unexpected(std::move(located.error()));
        }
        const auto [reservation, pages] = *located;
        return m_Writes.track(*reservation, pages.Start, pages.Size);
    }

    Result<void> TitleMemory::takeWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written)
    {
        std::scoped_lock lock(m_Mutex);
        auto located = locate(address, size);
        if (!located)
        {
            return std::unexpected(std::move(located.error()));
        }
        const auto [reservation, pages] = *located;
        const std::size_t first = written.size();
        auto taken = m_Writes.take(*reservation, pages.Start, pages.Size, written);
        // Reported at the addresses of the view the range names.
        const Address view = address / PageSize * PageSize;
        if (view != pages.Start)
        {
            for (std::size_t i = first; i < written.size(); i++)
            {
                written[i].Start = written[i].Start - pages.Start + view;
            }
        }
        return taken;
    }
}
