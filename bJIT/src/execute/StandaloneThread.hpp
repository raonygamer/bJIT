#pragma once

#include "guest/Reservation.hpp"

#include <bjit/guest/Execution.hpp>

namespace bjit::execute
{
    /// A stack and a minimal processor control region in guest memory, for running a guest
    /// without a kernel. A kernel lays out its threads' memory itself.
    class StandaloneThread
    {
    public:
        /// Prepares a thread that starts at an address and returns to ThreadExitAddress. Its
        /// memory is placed in the free guest space from @p searchFrom on, below 0x80000000,
        /// and committed.
        ///
        /// @param startAddress Where the thread starts.
        /// @param stackSize The stack's size, rounded up to whole reservation granules.
        /// @param searchFrom Where to look for free guest space.
        /// @return The thread, or the errors of guest::Reservation::ReserveWithin and
        ///         guest::Reservation::Commit.
        static Result<StandaloneThread> Create(guest::Address startAddress, std::uint32_t stackSize, guest::Address searchFrom);

        /// @param address Guest address to inspect.
        /// @param bytes Destination for a copy.
        /// @return Whether the stack or control region contains the entire range.
        bool Read(guest::Address address, std::span<std::byte> bytes) const
        {
            return stack.Read(address, bytes) || controlRegion.Read(address, bytes);
        }

        /// @return Where the thread starts, its stack pointer and its FS base.
        const guest::ThreadStart& Start() const noexcept
        {
            return start;
        }

    private:
        /// Makes a thread with no memory, for Create.
        StandaloneThread() = default;

        guest::Reservation stack;         ///< The stack.
        guest::Reservation controlRegion; ///< The KPCR, and the thread object on the next page.
        guest::ThreadStart start{};       ///< See Start.
    };
}
