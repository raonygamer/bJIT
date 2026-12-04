#pragma once

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>

namespace bjit
{
    // Owns a range of the process address space at a fixed title address. Pages start
    // inaccessible; committed pages read and write, never execute, and start zeroed.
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

        // The granularity a reservation's base and size must be aligned to.
        static std::size_t granularity() noexcept;

        AddressReservation() = default;
        AddressReservation(AddressReservation&& other) noexcept;
        AddressReservation& operator=(AddressReservation&& other) noexcept;
        AddressReservation(const AddressReservation&) = delete;
        AddressReservation& operator=(const AddressReservation&) = delete;
        ~AddressReservation();

        // Addresses are in the reservation's range, not its mirror's; a mirrored reservation
        // commits and decommits both. Committing pages that are already committed keeps their
        // contents.
        Result<void> commit(Address address, std::size_t size);
        void decommit(Address address, std::size_t size) noexcept;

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

        // Whether some of the reservation's writes are tracked; see WriteWatch. Decommitting
        // tracked memory keeps the mappings tracking relies on.
        bool tracked() const noexcept
        {
            return m_Tracked;
        }

        void setTracked() noexcept
        {
            m_Tracked = true;
        }

    private:
        AddressReservation(Address base, std::size_t size, Address mirror = 0, std::intptr_t backing = NoBacking) noexcept :
            m_Base(base),
            m_Size(size),
            m_Mirror(mirror),
            m_Backing(backing)
        {
        }

        void release() noexcept;

        // A mirrored reservation's memory object: a file descriptor, or a section handle.
        static constexpr std::intptr_t NoBacking = -1;

        Address m_Base = 0;
        std::size_t m_Size = 0;
        Address m_Mirror = 0;
        std::intptr_t m_Backing = NoBacking;
        bool m_Tracked = false;
    };
}
