#include "memory/AddressReservation.hpp"

#include <cstdint>
#include <cstring>
#include <format>
#include <utility>

namespace bjit
{
    Result<AddressReservation> AddressReservation::reserveWithin(Address low, Address high, std::size_t size)
    {
        const std::size_t step = granularity();
        const std::uint64_t first = (std::uint64_t(low) + step - 1) / step * step;
        for (std::uint64_t base = first; base + size <= high; base += step)
        {
            auto reservation = reserve(static_cast<Address>(base), size);
            if (reservation || reservation.error().Code != ErrorCode::AddressInUse)
            {
                return reservation;
            }
        }
        return fail(ErrorCode::OutOfMemory, std::format("no free {:#x} bytes within {:#x}-{:#x}", size, low, high));
    }

    AddressReservation::AddressReservation(AddressReservation&& other) noexcept :
        m_Base(std::exchange(other.m_Base, 0)),
        m_Size(std::exchange(other.m_Size, 0)),
        m_Mirror(std::exchange(other.m_Mirror, 0)),
        m_Backing(std::exchange(other.m_Backing, NoBacking)),
        m_Tracked(std::exchange(other.m_Tracked, false)),
        m_Commits(std::exchange(other.m_Commits, {}))
    {
    }

    AddressReservation& AddressReservation::operator=(AddressReservation&& other) noexcept
    {
        if (this != &other)
        {
            release();
            m_Base = std::exchange(other.m_Base, 0);
            m_Size = std::exchange(other.m_Size, 0);
            m_Mirror = std::exchange(other.m_Mirror, 0);
            m_Backing = std::exchange(other.m_Backing, NoBacking);
            m_Tracked = std::exchange(other.m_Tracked, false);
            m_Commits = std::exchange(other.m_Commits, {});
        }
        return *this;
    }

    Result<void> AddressReservation::commit(Address address, std::size_t size)
    {
        const std::size_t offset = address - m_Base;
        if (size == 0 || offset % CommitMap::GuestPageSize != 0 || size % CommitMap::GuestPageSize != 0 || offset + size > m_Size)
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot commit {:#x}+{:#x} in {:#x}+{:#x}", address, size, m_Base, m_Size));
        }
        for (const CommitMap::Range& pages : m_Commits.hostPagesToCommit(offset, size))
        {
            if (auto committed = commitHostPages(m_Base + Address(pages.Offset), pages.Size); !committed)
            {
                return committed;
            }
        }
        m_Commits.markCommitted(offset, size);
        return {};
    }

    void AddressReservation::decommit(Address address, std::size_t size)
    {
        const std::size_t offset = address - m_Base;
        if (size == 0 || offset % CommitMap::GuestPageSize != 0 || size % CommitMap::GuestPageSize != 0 || offset + size > m_Size)
        {
            return;
        }
        const CommitMap::Decommit decommit = m_Commits.decommit(offset, size);
        for (const CommitMap::Range& pages : decommit.HostPages)
        {
            decommitHostPages(m_Base + Address(pages.Offset), pages.Size);
        }
        // Guest pages that share a host page with committed ones; a mirror shares the memory.
        for (const CommitMap::Range& pages : decommit.Cleared)
        {
            std::memset(toPointer<void>(m_Base + Address(pages.Offset)), 0, pages.Size);
        }
    }

    AddressReservation::~AddressReservation()
    {
        release();
    }
}
