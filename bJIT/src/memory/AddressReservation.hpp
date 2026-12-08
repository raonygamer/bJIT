#pragma once

#include "memory/CommitMap.hpp"

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>

namespace bjit
{
    // Owns a range of the process address space at a fixed title address. Pages start
    // inaccessible; committed pages read and write, never execute, and start zeroed.
    //
    // Titles commit and decommit 4 KB pages, the Xbox's, which a host's pages may be larger
    // than: a host page is committed while any of its title pages is, so the title pages
    // around one committed with it can be read and written too. See CommitMap. Commits and
    // decommits are serialized by the owner.
    class AddressReservation
    {
    public:
        // Fails with AddressInUse when any part of the range is already mapped.
        static Result<AddressReservation> reserve(Address base, std::size_t size);

        // Reserves the first free range of the given size within [low, high).
        static Result<AddressReservation> reserveWithin(Address low, Address high, std::size_t size);

        // Reserves a range whose pages are also seen at mirror: one memory object mapped at
        // both, so that a page committed, written or decommitted at one address is so at the
        // other. Fails with AddressInUse when any part of either range is already mapped.
        static Result<AddressReservation> reserveMirrored(Address base, Address mirror, std::size_t size);

        // The granularity a reservation's base and size must be aligned to: a multiple of the
        // host's page size.
        static std::size_t granularity() noexcept;
        // The host's page size, which the system commits and protects memory in.
        static std::size_t pageSize() noexcept;

        AddressReservation() = default;
        AddressReservation(AddressReservation&& other) noexcept;
        AddressReservation& operator=(AddressReservation&& other) noexcept;
        AddressReservation(const AddressReservation&) = delete;
        AddressReservation& operator=(const AddressReservation&) = delete;
        ~AddressReservation();

        // The title pages of [address, address + size), which is in whole title pages and in
        // the reservation's range, not its mirror's; a mirrored reservation commits and
        // decommits both. Committing pages that are already committed keeps their contents;
        // decommitted pages read as zeros once committed again.
        Result<void> commit(Address address, std::size_t size);
        void decommit(Address address, std::size_t size);

        // Where the reservation's pages are also seen, or zero.
        Address mirror() const noexcept
        {
            return m_Mirror;
        }

        Address base() const noexcept
        {
            return m_Base;
        }

        std::size_t size() const noexcept
        {
            return m_Size;
        }

        // Whether some of the reservation's writes are tracked; see WriteWatch.
        bool tracked() const noexcept
        {
            return m_Tracked;
        }

        void setTracked() noexcept
        {
            m_Tracked = true;
        }

    private:
        AddressReservation(Address base, std::size_t size, Address mirror = 0, std::intptr_t backing = NoBacking) :
            m_Base(base),
            m_Size(size),
            m_Mirror(mirror),
            m_Backing(backing),
            m_Commits(size, pageSize())
        {
        }

        void release() noexcept;
        // The system's side of commit and decommit, in whole host pages.
        Result<void> commitHostPages(Address address, std::size_t size);
        void decommitHostPages(Address address, std::size_t size) noexcept;

        // A mirrored reservation's memory object: a file descriptor, or a section handle.
        static constexpr std::intptr_t NoBacking = -1;

        Address m_Base = 0;
        std::size_t m_Size = 0;
        Address m_Mirror = 0;
        std::intptr_t m_Backing = NoBacking;
        bool m_Tracked = false;
        CommitMap m_Commits;
    };
}
