#pragma once

#include "memory/AddressReservation.hpp"

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <vector>

namespace bjit
{
    // The tracking of writes to reserved memory: which pages were written since they were
    // last asked about. See Recompiler::trackGuestWrites.
    //
    // Writes are marked in GuestWrites' map, by translated code after each of its stores and
    // by host code; asking about pages takes their marks. A mirrored reservation's two views
    // have marks of their own, as the guest may write through either, so both are asked.
    //
    // Calls are serialized by the owner; the marks themselves are made on any thread.
    class WriteWatch
    {
    public:
        // Starts tracking the pages of [start, start + size) of the reservation, at its base
        // addresses: forgets their marks, and marks the reservation as tracked.
        void track(AddressReservation& reservation, Address start, std::size_t size) noexcept;
        // Appends the written pages of [start, start + size) at the reservation's base
        // addresses, and takes their marks.
        Result<void> take(const AddressReservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written);
        // Counts pages as written, where committing or decommitting them changed them
        // without a store.
        static void noteChanged(Address start, std::size_t size) noexcept;
        // Where the marks are, a byte for each page from page 0's, for code that marks its
        // own stores: GuestWrites::Written at a page's byte, after the store. The byte
        // after the last page's is no page's, and may be written too.
        static std::uintptr_t marks() noexcept;
    };
}
