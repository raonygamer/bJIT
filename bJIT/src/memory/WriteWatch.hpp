#pragma once

#include "memory/AddressReservation.hpp"

#include <bjit/Error.hpp>
#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace bjit
{
    // The host's tracking of writes to reserved memory: which pages were written since they
    // were last asked about. See Recompiler::trackTitleWrites.
    //
    // On Linux, userfaultfd write-protects tracked pages asynchronously, so that the first
    // write to one marks it written without stopping the writer, and PAGEMAP_SCAN reports
    // and protects the written pages again in one call. Each view of a mirrored reservation
    // has its own page tables, so both are tracked.
    //
    // Windows' own write watches cover private memory only, not the sections mirrored
    // reservations map, so there tracked pages are made read-only in every view instead.
    // The first write to one faults; resolve marks it written and makes it writable again,
    // and the write is retried. The host kernel's own writes into such a page fail rather
    // than fault, with ERROR_NOACCESS.
    //
    // One WriteWatch tracks writes at a time: on Windows, faults reach it process-wide.
    // Calls other than resolve are serialized by the owner.
    class WriteWatch
    {
    public:
        WriteWatch();
        ~WriteWatch();
        WriteWatch(const WriteWatch&) = delete;
        WriteWatch& operator=(const WriteWatch&) = delete;

        // Starts tracking the pages of [start, start + size) of the reservation, at its base
        // addresses, and marks the reservation as tracked.
        Result<void> track(AddressReservation& reservation, Address start, std::size_t size);
        // Appends the written pages of [start, start + size) at the reservation's base
        // addresses, and tracks them again.
        Result<void> take(const AddressReservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written);
        // Counts pages of a tracked reservation as written, where committing or decommitting
        // them changed them in a way the host does not see as a write.
        void noteChanged(const AddressReservation& reservation, Address start, std::size_t size) noexcept;
        // Stops tracking the reservation, which is being released.
        void forget(const AddressReservation& reservation) noexcept;

        // Resolves a write fault at address in a page tracking made read-only. False for
        // faults it did not cause. Safe from an exception handler on any thread.
        static bool resolve(std::uintptr_t address) noexcept;

    private:
        // Opens what tracking needs, once; Unsupported where the host lacks it.
        Result<void> open();

#ifdef _WIN32
        // The tracked ranges, with each page's state.
        struct Region;
        std::vector<std::unique_ptr<Region>> m_Regions;
#else
        static constexpr std::intptr_t NoHandle = -1;

        // The userfaultfd and /proc/self/pagemap.
        std::intptr_t m_Faults = NoHandle;
        std::intptr_t m_Pages = NoHandle;
        bool m_Opened = false;
        // Ranges committed or decommitted since last reported, which the kernel does not
        // always count as written: a mirrored reservation's pages given back are not.
        std::vector<AddressRange> m_Changed;
#endif
    };
}
