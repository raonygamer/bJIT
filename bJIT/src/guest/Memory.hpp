#pragma once

#include "guest/Reservation.hpp"
#include "guest/WriteWatch.hpp"

#include <bjit/Error.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace bjit::guest
{
    /// The memory a kernel allocates for the guest, at guest addresses: ranges are reserved
    /// first, then committed in pages, which can be read and written and start zeroed.
    /// Thread-safe.
    class Memory
    {
    public:
        /// Reserves a range at the lowest free address within bounds.
        ///
        /// @param low The lowest address it may start at.
        /// @param high The address it must end by.
        /// @param size Its size, rounded up to Reservation::GetGranularity.
        /// @return Where it starts, InvalidArgument where size is 0 or the bounds are
        ///         empty, or OutOfMemory where no such range is free.
        Result<Address> Reserve(Address low, Address high, std::uint32_t size);

        /// Reserves a range at an address.
        ///
        /// @param base Where it starts, aligned to Reservation::GetGranularity.
        /// @param size Its size, rounded up to Reservation::GetGranularity.
        /// @return Where it starts, InvalidArgument where it is not aligned or passes
        ///         4 GB, or AddressInUse where part of it is taken.
        Result<Address> ReserveAt(Address base, std::uint32_t size);

        /// Reserves a range whose pages are also seen at a second address. Commits and
        /// decommits may name either address; Release names base.
        ///
        /// @param base Where it starts.
        /// @param mirror Where its pages are also seen.
        /// @param size Its size, rounded up to Reservation::GetGranularity.
        /// @return Where it starts, or the errors of Reservation::ReserveMirrored.
        Result<Address> ReserveMirroredAt(Address base, Address mirror, std::uint32_t size);

        /// @param address First byte in a kernel allocation.
        /// @param bytes Destination for the guest bytes.
        /// @return Whether one reservation holds the whole range in committed pages.
        bool Read(Address address, std::span<std::byte> bytes);

        /// Commits the pages covering a range, which must lie in one reservation.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @return Nothing, NotFound where the range is not in one reservation, or the
        ///         errors of Reservation::Commit.
        Result<void> Commit(Address address, std::uint32_t size);

        /// Decommits the pages covering a range, which must lie in one reservation.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @return Nothing, or NotFound where the range is not in one reservation.
        Result<void> Decommit(Address address, std::uint32_t size);

        /// Releases a whole reservation.
        ///
        /// @param base Where it starts.
        /// @return Nothing, or NotFound where no reservation starts there.
        Result<void> Release(Address base);

        /// Starts tracking writes to a range; see Machine::TrackWrites.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @return Nothing, or NotFound where no part of it is reserved.
        Result<void> TrackWrites(Address address, std::uint32_t size);

        /// Takes the pages of a range written since last asked; see
        /// Machine::TakeWrites.
        ///
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @param written Where to append the written pages, in runs.
        /// @return Nothing, or Unsupported where part of the range is reserved but its
        ///         writes are not tracked.
        Result<void> TakeWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written);

    private:
        /// A range of whole pages.
        struct PageRange
        {
            Address Start;    ///< Where the first page starts.
            std::size_t Size; ///< How many bytes the pages have.
        };

        /// Finds the reservation holding a range's pages. Called locked.
        ///
        /// @param address Where the range starts, in a reservation or its mirror.
        /// @param size Its size.
        /// @return The reservation and the pages at its own addresses, or NotFound where
        ///         the range is not in one reservation.
        Result<std::pair<Reservation*, PageRange>> Locate(Address address, std::uint32_t size);

        /// Keeps a new reservation.
        ///
        /// @param reservation The reservation, or the error making it.
        /// @return Where it starts, or the error.
        Result<Address> Keep(Result<Reservation> reservation);

        /// Calls a function with each reservation holding pages of a range, through its own
        /// addresses or its mirror's. Called locked.
        ///
        /// @tparam Visit A function taking the reservation, the part's start at its own
        ///         addresses, the part's size, and where the range names the part, and
        ///         returning Result<void>.
        /// @param address Where the range starts.
        /// @param size Its size.
        /// @param visit The function.
        /// @return Nothing, or the first error visit returns.
        template <typename Visit>
        Result<void> ForEachPart(Address address, std::uint32_t size, Visit&& visit);

        std::mutex mutex;                            ///< Guards everything below.
        std::map<Address, Reservation> reservations; ///< The reservations, by where they start.
        std::map<Address, Address> mirrors;          ///< Mirrors, to the starts of the ranges they mirror.
        WriteWatch writes;                           ///< The tracking of writes.
        /// Last reservation visited for write tracking. Its map node stays valid until Release erases it.
        Reservation* lastPart = nullptr;
    };
}
