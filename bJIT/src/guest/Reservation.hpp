#pragma once

#include <bjit/Error.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bjit::guest
{
    /// Owns a range of the process's address space at a fixed guest address.
    ///
    /// Its pages start inaccessible. Committed pages can be read and written, never run,
    /// and start zeroed; decommitted ones read as zeros once committed again. Commits and
    /// decommits are in guest pages and are serialized by the owner. Guest pages
    /// sharing a larger host page remain mapped while any sibling is committed.
    class Reservation
    {
    public:
        /// Reserves a range at its guest address.
        ///
        /// @param base Where it starts, aligned to GetGranularity.
        /// @param size Its size, aligned to GetGranularity.
        /// @return The reservation, InvalidImage where the range is not aligned,
        ///         AddressInUse where part of it is mapped already, or Unsupported where
        ///         the host page size is incompatible.
        static Result<Reservation> Reserve(Address base, std::size_t size);

        /// Reserves the first free range of a size within bounds.
        ///
        /// @param low The lowest address it may start at.
        /// @param high The address it must end by.
        /// @param size Its size, aligned to GetGranularity.
        /// @return The reservation, or OutOfMemory where no such range is free.
        static Result<Reservation> ReserveWithin(Address low, Address high, std::size_t size);

        /// Reserves a range whose pages are also seen at a second address: one memory
        /// object mapped at both, so that a page committed, written or decommitted at one
        /// is so at the other.
        ///
        /// @param base Where the range starts.
        /// @param mirror Where its pages are also seen; the two must not overlap.
        /// @param size Its size, aligned to GetGranularity.
        /// @return The reservation, InvalidArgument where the ranges are not aligned or
        ///         overlap, or AddressInUse where part of either is mapped already.
        static Result<Reservation> ReserveMirrored(Address base, Address mirror, std::size_t size);

        /// @return Reservation alignment, the host page size on POSIX and 64 KB on Windows.
        static std::size_t GetGranularity() noexcept;

        /// @return The host's page size, which the system commits and protects memory in.
        static std::size_t GetPageSize() noexcept;

        /// Makes an empty reservation, which holds no range.
        Reservation() = default;
        /// Takes another reservation's range, leaving it empty.
        ///
        /// @param other The reservation to take from.
        Reservation(Reservation&& other) noexcept;
        /// Releases this reservation's range and takes another's, leaving it empty.
        ///
        /// @param other The reservation to take from.
        /// @return This reservation.
        Reservation& operator=(Reservation&& other) noexcept;
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        /// Releases the range.
        ~Reservation();

        /// Commits pages. Pages committed already keep their contents. A mirrored
        /// reservation's are committed at both addresses.
        ///
        /// @param address Where the pages start: in the reservation's range, not its
        ///        mirror's, and page-aligned.
        /// @param bytes How many bytes of pages.
        /// @return Nothing, InvalidArgument where the pages are not whole or not in the
        ///         range, or OutOfMemory where the system cannot commit them.
        Result<void> Commit(Address address, std::size_t bytes);

        /// Decommits pages, which read as zeros once committed again. Does nothing where
        /// they are not whole pages in the range.
        ///
        /// @param address Where the pages start, as for Commit.
        /// @param bytes How many bytes of pages.
        void Decommit(Address address, std::size_t bytes);

        /// Copies only ranges wholly committed in one view, while the owner holds the mapping stable.
        ///
        /// @param address First byte, in either view.
        /// @param bytes Destination, unchanged on failure.
        /// @return Whether the complete range was readable.
        bool Read(Address address, std::span<std::byte> bytes) const;

        /// @return Where the reservation's pages are also seen, or 0.
        Address GetMirror() const noexcept
        {
            return mirror;
        }

        /// @return Where the range starts.
        Address GetBase() const noexcept
        {
            return base;
        }

        /// @return The range's size.
        std::size_t GetSize() const noexcept
        {
            return size;
        }

        /// @return Whether writes to some of its pages are tracked; see WriteWatch.
        bool IsTracked() const noexcept
        {
            return tracked;
        }

        /// Records that writes to some of its pages are tracked.
        void SetTracked() noexcept
        {
            tracked = true;
        }

    private:
        /// A mirrored reservation's memory object where there is none.
        static constexpr std::intptr_t NoBacking = -1;

        /// Takes a range the system has reserved.
        ///
        /// @param rangeBase Where it starts.
        /// @param rangeSize Its size.
        /// @param rangeMirror Where its pages are also seen, or 0.
        /// @param rangeBacking Its memory object where mirrored: a file descriptor, or a
        ///        section handle.
        Reservation(Address rangeBase, std::size_t rangeSize, Address rangeMirror = 0, std::intptr_t rangeBacking = NoBacking) :
            base(rangeBase),
            size(rangeSize),
            mirror(rangeMirror),
            backing(rangeBacking)
        {
        }

        /// Gives the range back to the system, or to the arena, leaving the reservation
        /// empty.
        void Release() noexcept;

        /// The system's side of Commit, for whole host pages. Platform-specific.
        ///
        /// @param address Where the pages start.
        /// @param bytes How many bytes of pages.
        /// @return Nothing, or OutOfMemory.
        Result<void> CommitPages(Address address, std::size_t bytes);

        /// The system's side of Decommit, for whole host pages. Platform-specific.
        ///
        /// @param address Where the pages start.
        /// @param bytes How many bytes of pages.
        void DecommitPages(Address address, std::size_t bytes) noexcept;

        Address base = 0;                  ///< See GetBase.
        std::size_t size = 0;              ///< See GetSize; 0 when empty.
        Address mirror = 0;                ///< See GetMirror.
        std::intptr_t backing = NoBacking; ///< A mirrored range's memory object.
        std::vector<bool> committed;       ///< One bit per page, shared by both views. Empty until first commit.
        bool tracked = false;              ///< See IsTracked.
    };
}
