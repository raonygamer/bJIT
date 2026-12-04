#include "memory/WriteWatch.hpp"

#include <algorithm>
#include <atomic>
#include <format>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    namespace
    {
        constexpr std::size_t s_PageSize = 0x1000;

        enum PageState : std::uint8_t
        {
            // Read-only in every view: the first write faults.
            Armed,
            // Written since last reported, and writable.
            Written
        };

        // The tracking WriteWatch, which faults reach, and the lock that keeps its regions
        // while a fault reads them.
        std::atomic<WriteWatch*> s_Active{ nullptr };
        SRWLOCK s_Lock = SRWLOCK_INIT;
        void* s_Handler = nullptr;

        LONG CALLBACK handleException(EXCEPTION_POINTERS* exception)
        {
            const EXCEPTION_RECORD& record = *exception->ExceptionRecord;
            // A write: the first parameter is 1, the second the address.
            if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2 && record.ExceptionInformation[0] == 1 && WriteWatch::resolve(record.ExceptionInformation[1]))
            {
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }
    }

    struct WriteWatch::Region
    {
        Address Base = 0;
        // The same pages' other view, or zero.
        Address Mirror = 0;
        std::size_t Pages = 0;
        std::unique_ptr<std::atomic<std::uint8_t>[]> States;

        // The page index of a host address in either view, or Pages.
        std::size_t pageAt(std::uintptr_t address) const noexcept
        {
            for (const Address view : { Base, Mirror })
            {
                const auto host = reinterpret_cast<std::uintptr_t>(toPointer<void>(view));
                if (view && address >= host && address - host < Pages * s_PageSize)
                {
                    return (address - host) / s_PageSize;
                }
            }
            return Pages;
        }

        // Sets the protection of count pages from first in every view.
        bool protect(std::size_t first, std::size_t count, DWORD protection) const noexcept
        {
            bool done = true;
            for (const Address view : { Base, Mirror })
            {
                DWORD previous;
                if (view && !VirtualProtect(toPointer<void>(view + static_cast<Address>(first * s_PageSize)), count * s_PageSize, protection, &previous))
                {
                    done = false;
                }
            }
            return done;
        }
    };

    WriteWatch::WriteWatch() = default;

    WriteWatch::~WriteWatch()
    {
        if (m_Regions.empty())
        {
            return;
        }
        AcquireSRWLockExclusive(&s_Lock);
        // Pages still read-only become writable, as committed pages are without tracking.
        for (const auto& region : m_Regions)
        {
            for (std::size_t page = 0; page < region->Pages;)
            {
                std::size_t runEnd = page;
                while (runEnd < region->Pages && region->States[runEnd].load() == Armed)
                {
                    runEnd++;
                }
                if (runEnd != page)
                {
                    region->protect(page, runEnd - page, PAGE_READWRITE);
                }
                page = runEnd + 1;
            }
        }
        s_Active.store(nullptr);
        ReleaseSRWLockExclusive(&s_Lock);
        if (s_Handler)
        {
            RemoveVectoredExceptionHandler(s_Handler);
            s_Handler = nullptr;
        }
    }

    Result<void> WriteWatch::open()
    {
        WriteWatch* expected = nullptr;
        if (!s_Active.compare_exchange_strong(expected, this) && expected != this)
        {
            return fail(ErrorCode::Unsupported, "another Recompiler tracks writes");
        }
        if (!s_Handler)
        {
            // First, so that faults in tracked pages are resolved before anything else sees
            // them. The fault handler of translated code resolves them as well, whichever of
            // the two runs first.
            s_Handler = AddVectoredExceptionHandler(1, handleException);
            if (!s_Handler)
            {
                s_Active.store(nullptr);
                return fail(ErrorCode::OutOfMemory, "cannot install the write fault handler");
            }
        }
        return {};
    }

    Result<void> WriteWatch::track(AddressReservation& reservation, Address start, std::size_t size)
    {
        if (auto opened = open(); !opened)
        {
            return opened;
        }
        for (const auto& region : m_Regions)
        {
            const bool inside = start >= region->Base && std::uint64_t(start) + size <= region->Base + region->Pages * s_PageSize;
            const bool apart = std::uint64_t(start) + size <= region->Base || start >= region->Base + region->Pages * s_PageSize;
            if (inside)
            {
                return {};
            }
            if (!apart)
            {
                return fail(ErrorCode::InvalidArgument, std::format("{:#x}+{:#x} overlaps writes tracked already", start, size));
            }
        }
        auto region = std::make_unique<Region>();
        region->Base = start;
        region->Mirror = reservation.mirror() ? start - reservation.base() + reservation.mirror() : 0;
        region->Pages = size / s_PageSize;
        region->States = std::make_unique<std::atomic<std::uint8_t>[]>(region->Pages);
        // Every page starts written, and the region is seen by faults before any page is
        // made read-only, so that a write in between is resolved.
        for (std::size_t page = 0; page < region->Pages; page++)
        {
            region->States[page].store(Written, std::memory_order_relaxed);
        }
        Region& tracked = *region;
        AcquireSRWLockExclusive(&s_Lock);
        m_Regions.push_back(std::move(region));
        ReleaseSRWLockExclusive(&s_Lock);
        // Committed runs are armed, one call each; the rest stay written, so that they are
        // reported once committed, and armed by that report.
        for (std::size_t page = 0; page < tracked.Pages;)
        {
            MEMORY_BASIC_INFORMATION information;
            if (!VirtualQuery(toPointer<void>(start + static_cast<Address>(page * s_PageSize)), &information, sizeof(information)))
            {
                break;
            }
            const std::uintptr_t runEnd = reinterpret_cast<std::uintptr_t>(information.BaseAddress) + information.RegionSize;
            const auto hostStart = reinterpret_cast<std::uintptr_t>(toPointer<void>(start));
            const std::size_t last = std::min<std::size_t>(tracked.Pages, (runEnd - hostStart) / s_PageSize);
            if (information.State == MEM_COMMIT && tracked.protect(page, last - page, PAGE_READONLY))
            {
                for (std::size_t armed = page; armed < last; armed++)
                {
                    tracked.States[armed].store(Armed, std::memory_order_release);
                }
            }
            page = std::max(last, page + 1);
        }
        reservation.setTracked();
        return {};
    }

    Result<void> WriteWatch::take(const AddressReservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written)
    {
        static_cast<void>(reservation);
        const std::uint64_t end = std::uint64_t(start) + size;
        bool covered = false;
        for (const auto& region : m_Regions)
        {
            const std::uint64_t regionEnd = region->Base + region->Pages * s_PageSize;
            if (end <= region->Base || start >= regionEnd)
            {
                continue;
            }
            covered = covered || (start >= region->Base && end <= regionEnd);
            const std::size_t first = (std::max<std::uint64_t>(start, region->Base) - region->Base) / s_PageSize;
            const std::size_t last = (std::min(end, regionEnd) - region->Base + s_PageSize - 1) / s_PageSize;
            for (std::size_t page = first; page < last;)
            {
                if (region->States[page].load(std::memory_order_acquire) != Written)
                {
                    page++;
                    continue;
                }
                std::size_t runEnd = page + 1;
                while (runEnd < last && region->States[runEnd].load(std::memory_order_acquire) == Written)
                {
                    runEnd++;
                }
                // Read-only first, then armed: a write in between faults and retries until
                // the page is armed, then is seen by the next report.
                if (region->protect(page, runEnd - page, PAGE_READONLY))
                {
                    for (std::size_t armed = page; armed < runEnd; armed++)
                    {
                        region->States[armed].store(Armed, std::memory_order_release);
                    }
                }
                written.push_back({ region->Base + static_cast<Address>(page * s_PageSize), static_cast<std::uint32_t>((runEnd - page) * s_PageSize) });
                page = runEnd;
            }
        }
        if (!covered)
        {
            return fail(ErrorCode::Unsupported, std::format("writes to {:#x}+{:#x} are not tracked", start, size));
        }
        return {};
    }

    void WriteWatch::noteChanged(const AddressReservation& reservation, Address start, std::size_t size) noexcept
    {
        static_cast<void>(reservation);
        // Committing makes pages writable again, in one view; decommitting discards their
        // contents. Written pages are writable in every view, outside a report.
        for (const auto& region : m_Regions)
        {
            const std::uint64_t regionEnd = region->Base + region->Pages * s_PageSize;
            const std::uint64_t end = std::uint64_t(start) + size;
            if (end <= region->Base || start >= regionEnd)
            {
                continue;
            }
            const std::size_t first = (std::max<std::uint64_t>(start, region->Base) - region->Base) / s_PageSize;
            const std::size_t last = (std::min(end, regionEnd) - region->Base + s_PageSize - 1) / s_PageSize;
            region->protect(first, last - first, PAGE_READWRITE);
            for (std::size_t page = first; page < last; page++)
            {
                region->States[page].store(Written, std::memory_order_release);
            }
        }
    }

    void WriteWatch::forget(const AddressReservation& reservation) noexcept
    {
        AcquireSRWLockExclusive(&s_Lock);
        std::erase_if(m_Regions, [&](const std::unique_ptr<Region>& region)
        {
            return region->Base >= reservation.base() && region->Base - reservation.base() < reservation.size();
        });
        ReleaseSRWLockExclusive(&s_Lock);
    }

    bool WriteWatch::resolve(std::uintptr_t address) noexcept
    {
        bool resolved = false;
        AcquireSRWLockShared(&s_Lock);
        if (const WriteWatch* watch = s_Active.load())
        {
            for (const auto& region : watch->m_Regions)
            {
                const std::size_t page = region->pageAt(address);
                if (page == region->Pages)
                {
                    continue;
                }
                std::uint8_t expected = Armed;
                if (region->States[page].compare_exchange_strong(expected, Written, std::memory_order_acq_rel))
                {
                    region->protect(page, 1, PAGE_READWRITE);
                    resolved = true;
                }
                else
                {
                    // Written already: another fault is making it writable, or a report is
                    // arming it. Retried until then; any other fault is not tracking's.
                    MEMORY_BASIC_INFORMATION information;
                    resolved = VirtualQuery(reinterpret_cast<void*>(address), &information, sizeof(information)) && information.State == MEM_COMMIT && information.Protect == PAGE_READONLY;
                }
                break;
            }
        }
        ReleaseSRWLockShared(&s_Lock);
        return resolved;
    }
}
