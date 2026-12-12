#pragma once

#include "guest/Reservation.hpp"

#include <bjit/Error.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <vector>

namespace bjit::guest
{
    /// Tracks writes to reserved memory: which pages were written since they were last
    /// asked about. See Machine::TrackWrites.
    ///
    /// Writes are marked in WriteMarks, by translated code after each of its stores and by
    /// host code; asking about pages takes their marks. A mirrored reservation's two views
    /// have marks of their own, as the guest may write through either, so both are asked.
    ///
    /// @note Calls are serialized by the owner; the marks themselves are made on any thread.
    /// @see WriteMarks, the map of marks, a byte per page; translate::WritePlan, which decides
    ///      which stores of translated code mark, and how; translate::amd64::marks, the
    ///      registers the emitted marking code uses.
    class WriteWatch
    {
    public:
        /// Starts tracking pages of a reservation: forgets their marks, and records that
        /// the reservation is tracked.
        ///
        /// @param reservation The reservation.
        /// @param start Where the pages start, at its own addresses.
        /// @param size How many bytes of pages.
        void Track(Reservation& reservation, Address start, std::size_t size) noexcept;

        /// Takes the marks of pages of a reservation, through both its views.
        ///
        /// @param reservation The reservation.
        /// @param start Where the pages start, at its own addresses.
        /// @param size How many bytes of pages.
        /// @param written Where to append the written pages, at the reservation's own
        ///        addresses, in runs.
        /// @return Nothing, or Unsupported where the reservation is not tracked.
        Result<void> Take(const Reservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written);

        /// Counts pages as written where committing or decommitting them changed them
        /// without a store.
        ///
        /// @param start Where the pages start.
        /// @param size How many bytes of pages.
        static void NoteChanged(Address start, std::size_t size) noexcept;
    };
}
