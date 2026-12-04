#include "memory/WriteWatch.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>

#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace bjit
{
    WriteWatch::WriteWatch() = default;

    bool WriteWatch::resolve(std::uintptr_t) noexcept
    {
        return false;
    }

    void WriteWatch::noteChanged(const AddressReservation&, Address start, std::size_t size) noexcept
    {
        // Merged with the ranges it overlaps or touches, so that the list stays as long as
        // the memory is fragmented, however often nobody asks.
        std::uint64_t from = start;
        std::uint64_t to = std::uint64_t(start) + size;
        std::erase_if(m_Changed, [&](const AddressRange& range)
        {
            const std::uint64_t rangeEnd = std::uint64_t(range.Start) + range.Size;
            if (rangeEnd < from || range.Start > to)
            {
                return false;
            }
            from = std::min<std::uint64_t>(from, range.Start);
            to = std::max(to, rangeEnd);
            return true;
        });
        try
        {
            m_Changed.push_back({ static_cast<Address>(from), static_cast<std::uint32_t>(to - from) });
        }
        catch (...)
        {
            // Unlikely enough that reporting the pages is left to the kernel.
        }
    }

    // Unmapping the reservation ends its tracking.
    void WriteWatch::forget(const AddressReservation& reservation) noexcept
    {
        std::erase_if(m_Changed, [&](const AddressRange& range)
        {
            return range.Start >= reservation.base() && range.Start - reservation.base() < reservation.size();
        });
    }

#if defined(__linux__) && defined(PAGEMAP_SCAN) && defined(UFFD_FEATURE_WP_ASYNC)
    namespace
    {
        // The views of a reservation's range: its own addresses, and its mirror's.
        std::array<Address, 2> viewsOf(const AddressReservation& reservation, Address start)
        {
            return { start, reservation.mirror() ? start - reservation.base() + reservation.mirror() : Address(0) };
        }
    }

    WriteWatch::~WriteWatch()
    {
        for (const std::intptr_t handle : { m_Faults, m_Pages })
        {
            if (handle != NoHandle)
            {
                close(static_cast<int>(handle));
            }
        }
    }

    Result<void> WriteWatch::open()
    {
        if (m_Opened)
        {
            return m_Faults != NoHandle ? Result<void>() : fail(ErrorCode::Unsupported, "the host cannot track writes");
        }
        m_Opened = true;
        // Faults are never read: the kernel resolves them itself. Faults in the kernel's own
        // writes resolve the same way, so user mode only suffices, and needs no privilege.
        const int faults = static_cast<int>(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
        if (faults < 0)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot track writes: userfaultfd: {}", std::strerror(errno)));
        }
        uffdio_api api{ .api = UFFD_API, .features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED | UFFD_FEATURE_WP_HUGETLBFS_SHMEM, .ioctls = 0 };
        const int pages = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (ioctl(faults, UFFDIO_API, &api) != 0 || pages < 0)
        {
            const int error = errno;
            close(faults);
            if (pages >= 0)
            {
                close(pages);
            }
            return fail(ErrorCode::Unsupported, std::format("cannot track writes: {}", std::strerror(error)));
        }
        m_Faults = faults;
        m_Pages = pages;
        return {};
    }

    Result<void> WriteWatch::track(AddressReservation& reservation, Address start, std::size_t size)
    {
        if (auto opened = open(); !opened)
        {
            return opened;
        }
        for (const Address view : viewsOf(reservation, start))
        {
            if (!view)
            {
                continue;
            }
            const uffdio_range range{ .start = reinterpret_cast<std::uint64_t>(toPointer<void>(view)), .len = size };
            uffdio_register registration{ .range = range, .mode = UFFDIO_REGISTER_MODE_WP, .ioctls = 0 };
            uffdio_writeprotect protection{ .range = range, .mode = UFFDIO_WRITEPROTECT_MODE_WP };
            if (ioctl(static_cast<int>(m_Faults), UFFDIO_REGISTER, &registration) != 0 || ioctl(static_cast<int>(m_Faults), UFFDIO_WRITEPROTECT, &protection) != 0)
            {
                return fail(ErrorCode::Unsupported, std::format("cannot track writes to {:#x}+{:#x}: {}", view, size, std::strerror(errno)));
            }
        }
        reservation.setTracked();
        return {};
    }

    Result<void> WriteWatch::take(const AddressReservation& reservation, Address start, std::size_t size, std::vector<AddressRange>& written)
    {
        if (!reservation.tracked() || m_Faults == NoHandle)
        {
            return fail(ErrorCode::Unsupported, std::format("writes to {:#x}+{:#x} are not tracked", start, size));
        }
        // The changed ranges' parts in the range, which leave the list.
        const std::uint64_t end = std::uint64_t(start) + size;
        for (std::size_t i = 0; i < m_Changed.size();)
        {
            const AddressRange range = m_Changed[i];
            const std::uint64_t rangeEnd = std::uint64_t(range.Start) + range.Size;
            if (rangeEnd <= start || range.Start >= end)
            {
                i++;
                continue;
            }
            const std::uint64_t from = std::max<std::uint64_t>(range.Start, start);
            const std::uint64_t to = std::min(rangeEnd, end);
            written.push_back({ static_cast<Address>(from), static_cast<std::uint32_t>(to - from) });
            m_Changed.erase(m_Changed.begin() + static_cast<std::ptrdiff_t>(i));
            if (range.Start < from)
            {
                m_Changed.push_back({ range.Start, static_cast<std::uint32_t>(from - range.Start) });
            }
            if (to < rangeEnd)
            {
                m_Changed.push_back({ static_cast<Address>(to), static_cast<std::uint32_t>(rangeEnd - to) });
            }
        }
        for (const Address view : viewsOf(reservation, start))
        {
            if (!view)
            {
                continue;
            }
            // Reports written pages and write-protects them again, a batch at a time.
            std::array<page_region, 32> regions;
            // The scan is in host addresses.
            const auto host = reinterpret_cast<std::uint64_t>(toPointer<void>(view));
            std::uint64_t from = host;
            const std::uint64_t viewEnd = host + size;
            while (from < viewEnd)
            {
                pm_scan_arg scan{};
                scan.size = sizeof(scan);
                scan.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
                scan.start = from;
                scan.end = viewEnd;
                scan.vec = reinterpret_cast<std::uint64_t>(regions.data());
                scan.vec_len = regions.size();
                scan.category_mask = PAGE_IS_WRITTEN;
                scan.return_mask = PAGE_IS_WRITTEN;
                const long found = ioctl(static_cast<int>(m_Pages), PAGEMAP_SCAN, &scan);
                if (found < 0)
                {
                    return fail(ErrorCode::Unsupported, std::format("cannot read writes to {:#x}+{:#x}: {}", view, size, std::strerror(errno)));
                }
                for (long i = 0; i < found; i++)
                {
                    // At the reservation's own addresses, whichever view was written.
                    const Address at = static_cast<Address>(regions[i].start - host) + start;
                    written.push_back({ at, static_cast<std::uint32_t>(regions[i].end - regions[i].start) });
                }
                // A full batch stops the walk early, where the next one resumes.
                if (static_cast<std::size_t>(found) < regions.size())
                {
                    break;
                }
                from = scan.walk_end;
            }
        }
        return {};
    }
#else
    WriteWatch::~WriteWatch() = default;

    Result<void> WriteWatch::open()
    {
        return fail(ErrorCode::Unsupported, "the host cannot track writes");
    }

    Result<void> WriteWatch::track(AddressReservation&, Address, std::size_t)
    {
        return open();
    }

    Result<void> WriteWatch::take(const AddressReservation&, Address, std::size_t, std::vector<AddressRange>&)
    {
        return open();
    }
#endif
}
