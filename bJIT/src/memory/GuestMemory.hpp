#pragma once

#include "memory/AddressReservation.hpp"
#include "memory/WriteWatch.hpp"

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace bjit
{
    // Memory a kernel allocates for the guest at guest addresses. Ranges are reserved first,
    // then committed in pages, which read and write and start zeroed. Thread-safe.
    class GuestMemory
    {
    public:
        // The granularity of commits and decommits: the guest's pages, which the host's may
        // be larger than. See AddressReservation.
        static constexpr std::uint32_t PageSize = CommitMap::GuestPageSize;

        // Reserves size bytes, rounded up to the reservation granularity, at the lowest free
        // address within [low, high).
        Result<Address> reserve(Address low, Address high, std::uint32_t size);
        // Fails with AddressInUse when any part of the range is taken.
        Result<Address> reserveAt(Address base, std::uint32_t size);
        // Reserves a range at base whose pages are also seen at mirror. Commits and decommits
        // may name either address; release names base.
        Result<Address> reserveMirroredAt(Address base, Address mirror, std::uint32_t size);

        // The pages covering [address, address + size) must lie in one reservation.
        Result<void> commit(Address address, std::uint32_t size);
        Result<void> decommit(Address address, std::uint32_t size);

        // Releases the whole reservation that starts at base.
        Result<void> release(Address base);

        // See Recompiler::trackGuestWrites and Recompiler::takeGuestWrites.
        Result<void> trackWrites(Address address, std::uint32_t size);
        Result<void> takeWrites(Address address, std::uint32_t size, std::vector<AddressRange>& written);

    private:
        struct PageRange
        {
            Address Start;
            std::size_t Size;
        };

        // The reservation holding the pages of [address, address + size). Called locked.
        Result<std::pair<AddressReservation*, PageRange>> locate(Address address, std::uint32_t size);
        Result<Address> track(Result<AddressReservation> reservation);
        // Calls visit with each reservation holding pages of [address, address + size),
        // through its own addresses or its mirror's: the reservation, the part's start at
        // its own addresses and its size, and where the range names the part. Called locked.
        template <typename Visit>
        Result<void> forEachPart(Address address, std::uint32_t size, Visit&& visit);

        std::mutex m_Mutex;
        std::map<Address, AddressReservation> m_Reservations;
        // The mirrors of mirrored reservations, to the bases they mirror.
        std::map<Address, Address> m_Mirrors;
        WriteWatch m_Writes;
    };
}
