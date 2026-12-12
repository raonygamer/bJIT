#include "guest/Reservation.hpp"

#include <cstdint>
#include <format>
#include <utility>

namespace bjit::guest
{
    namespace
    {
        /// Whether a range is whole pages within a reservation's.
        ///
        /// @param offset Where the range starts, from the reservation's start.
        /// @param bytes Its size.
        /// @param rangeSize The reservation's size.
        /// @return True where it is not empty, starts and ends on pages, and fits.
        bool IsWholePages(std::size_t offset, std::size_t bytes, std::size_t rangeSize) noexcept
        {
            return bytes != 0 && offset % PageSize == 0 && bytes % PageSize == 0 && offset + bytes <= rangeSize;
        }
    }

    Result<Reservation> Reservation::ReserveWithin(Address low, Address high, std::size_t size)
    {
        const std::size_t step = GetGranularity();
        const std::uint64_t first = (std::uint64_t(low) + step - 1) / step * step;
        for (std::uint64_t base = first; base + size <= high; base += step)
        {
            auto reservation = Reserve(static_cast<Address>(base), size);
            if (reservation || reservation.error().Code != ErrorCode::AddressInUse)
            {
                return reservation;
            }
        }
        return fail(ErrorCode::OutOfMemory, std::format("no free {:#x} bytes within {:#x}-{:#x}", size, low, high));
    }

    Reservation::Reservation(Reservation&& other) noexcept :
        base(std::exchange(other.base, 0)),
        size(std::exchange(other.size, 0)),
        mirror(std::exchange(other.mirror, 0)),
        backing(std::exchange(other.backing, NoBacking)),
        tracked(std::exchange(other.tracked, false))
    {
    }

    Reservation& Reservation::operator=(Reservation&& other) noexcept
    {
        if (this != &other)
        {
            Release();
            base = std::exchange(other.base, 0);
            size = std::exchange(other.size, 0);
            mirror = std::exchange(other.mirror, 0);
            backing = std::exchange(other.backing, NoBacking);
            tracked = std::exchange(other.tracked, false);
        }
        return *this;
    }

    Reservation::~Reservation()
    {
        Release();
    }

    Result<void> Reservation::Commit(Address address, std::size_t bytes)
    {
        if (!IsWholePages(address - base, bytes, size))
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot commit {:#x}+{:#x} in {:#x}+{:#x}", address, bytes, base, size));
        }
        return CommitPages(address, bytes);
    }

    void Reservation::Decommit(Address address, std::size_t bytes)
    {
        if (IsWholePages(address - base, bytes, size))
        {
            DecommitPages(address, bytes);
        }
    }
}
