#include "memory/AddressReservation.hpp"
#include "memory/TitleArena.hpp"

#include <cerrno>
#include <cstring>
#include <format>
#include <sys/mman.h>
#include <unistd.h>

namespace bjit
{
    namespace
    {
        bool aligned(Address base, std::size_t size)
        {
            return size != 0 && base % AddressReservation::granularity() == 0 && size % AddressReservation::granularity() == 0;
        }

        // Maps size bytes at exactly base, or fails with AddressInUse when something is there.
        // With based addressing the range is claimed, and the mapping replaces the arena's.
        Result<void> mapAt(Address base, std::size_t size, int flags, int file)
        {
            if (TitleArena::based())
            {
                flags |= MAP_FIXED;
            }
#ifdef MAP_FIXED_NOREPLACE
            else
            {
                flags |= MAP_FIXED_NOREPLACE;
            }
#endif
            void* requested = toPointer<void>(base);
            void* mapped = mmap(requested, size, PROT_NONE, flags, file, 0);
            if (mapped == MAP_FAILED)
            {
                const int error = errno;
                return fail(error == EEXIST ? ErrorCode::AddressInUse : ErrorCode::OutOfMemory, std::format("cannot reserve {:#x}+{:#x}: {}", base, size, std::strerror(error)));
            }
            // Kernels without MAP_FIXED_NOREPLACE treat the address as a hint.
            if (mapped != requested)
            {
                munmap(mapped, size);
                return fail(ErrorCode::AddressInUse, std::format("cannot reserve {:#x}+{:#x}: range is in use", base, size));
            }
            return {};
        }

        // An anonymous memory object of size bytes, which reads as zeros until written.
        int createMemoryObject(std::size_t size)
        {
            const int file = memfd_create("bjit-title-memory", MFD_CLOEXEC);
            if (file >= 0 && ftruncate(file, static_cast<off_t>(size)) != 0)
            {
                close(file);
                return -1;
            }
            return file;
        }

        // Gives a range back: to the arena with based addressing, else to the system.
        void unmapAt(Address base, std::size_t size) noexcept
        {
            if (TitleArena::based())
            {
                mmap(toPointer<void>(base), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            }
            else
            {
                munmap(toPointer<void>(base), size);
            }
        }
    }

    Result<std::uintptr_t> TitleArena::reserveArena(std::uintptr_t preferred)
    {
        constexpr int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
        void* wanted = reinterpret_cast<void*>(preferred - GuardBelow);
        if (void* placed = mmap(wanted, Span, PROT_NONE, flags, -1, 0); placed == wanted)
        {
            return preferred;
        }
        else if (placed != MAP_FAILED)
        {
            munmap(placed, Span);
        }
        // Enough to align the arena and its guards within.
        const std::uint64_t mapped = Span + TitleSize;
        void* raw = mmap(nullptr, mapped, PROT_NONE, flags, -1, 0);
        if (raw == MAP_FAILED)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot reserve {:#x} bytes for title memory: {}", mapped, std::strerror(errno)));
        }
        const auto start = reinterpret_cast<std::uintptr_t>(raw);
        const std::uintptr_t base = (start + GuardBelow + TitleSize - 1) & ~(TitleSize - 1);
        const std::uintptr_t first = base - GuardBelow;
        const std::uintptr_t last = first + Span;
        if (first > start)
        {
            munmap(raw, first - start);
        }
        if (start + mapped > last)
        {
            munmap(reinterpret_cast<void*>(last), start + mapped - last);
        }
        return base;
    }

    Result<void> TitleArena::carve(std::uintptr_t, std::uint64_t)
    {
        // A reservation's mappings replace the arena's in place.
        return {};
    }

    void TitleArena::restore(std::uintptr_t, std::uint64_t) noexcept
    {
    }

    bool TitleArena::identityFree(Address base, std::size_t size) noexcept
    {
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
        flags |= MAP_FIXED_NOREPLACE;
#endif
        void* requested = reinterpret_cast<void*>(static_cast<std::uintptr_t>(base));
        void* mapped = mmap(requested, size, PROT_NONE, flags, -1, 0);
        if (mapped == MAP_FAILED)
        {
            return false;
        }
        munmap(mapped, size);
        return mapped == requested;
    }

    Result<AddressReservation> AddressReservation::reserve(Address base, std::size_t size)
    {
        if (!aligned(base, size))
        {
            return fail(ErrorCode::InvalidImage, std::format("range {:#x}+{:#x} is not page aligned", base, size));
        }
        if (auto claimed = TitleArena::claim(base, size); !claimed)
        {
            return std::unexpected(std::move(claimed.error()));
        }
        if (auto mapped = mapAt(base, size, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1); !mapped)
        {
            TitleArena::unclaim(base);
            return std::unexpected(std::move(mapped.error()));
        }
        return AddressReservation(base, size);
    }

    Result<AddressReservation> AddressReservation::reserveMirrored(Address base, Address mirror, std::size_t size)
    {
        if (!aligned(base, size) || !aligned(mirror, size) || (base < mirror ? mirror - base : base - mirror) < size)
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot mirror {:#x}+{:#x} at {:#x}", base, size, mirror));
        }
        if (auto claimed = TitleArena::claim(base, size); !claimed)
        {
            return std::unexpected(std::move(claimed.error()));
        }
        if (auto claimed = TitleArena::claim(mirror, size); !claimed)
        {
            TitleArena::unclaim(base);
            return std::unexpected(std::move(claimed.error()));
        }
        const auto unclaim = [&]
        {
            TitleArena::unclaim(base);
            TitleArena::unclaim(mirror);
        };
        const int file = createMemoryObject(size);
        if (file < 0)
        {
            const int error = errno;
            unclaim();
            return fail(ErrorCode::OutOfMemory, std::format("cannot create memory for {:#x}+{:#x}: {}", base, size, std::strerror(error)));
        }
        if (auto mapped = mapAt(base, size, MAP_SHARED, file); !mapped)
        {
            close(file);
            unclaim();
            return std::unexpected(std::move(mapped.error()));
        }
        if (auto mapped = mapAt(mirror, size, MAP_SHARED, file); !mapped)
        {
            unmapAt(base, size);
            close(file);
            unclaim();
            return std::unexpected(std::move(mapped.error()));
        }
        return AddressReservation(base, size, mirror, file);
    }

    std::size_t AddressReservation::granularity() noexcept
    {
        static const std::size_t s_PageSize = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        return s_PageSize;
    }

    Result<void> AddressReservation::commit(Address address, std::size_t size)
    {
        for (const Address view : { address, m_Mirror ? address - m_Base + m_Mirror : Address(0) })
        {
            if (view && mprotect(toPointer<void>(view), size, PROT_READ | PROT_WRITE) != 0)
            {
                return fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: {}", view, size, std::strerror(errno)));
            }
        }
        return {};
    }

    void AddressReservation::decommit(Address address, std::size_t size) noexcept
    {
        if (!m_Mirror && m_Tracked)
        {
            // Write tracking is the mapping's, which replacing it would end: its pages are
            // given back instead, and read as zeros once committed again.
            madvise(toPointer<void>(address), size, MADV_DONTNEED);
            mprotect(toPointer<void>(address), size, PROT_NONE);
            return;
        }
        if (!m_Mirror)
        {
            // Replacing the pages discards their contents and keeps the range reserved.
            mmap(toPointer<void>(address), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            return;
        }
        // The memory object gives the pages back, and they read as zeros once committed again.
        const Address mirror = address - m_Base + m_Mirror;
#ifdef __linux__
        if (madvise(toPointer<void>(address), size, MADV_REMOVE) != 0)
#endif
        {
            mprotect(toPointer<void>(address), size, PROT_READ | PROT_WRITE);
            std::memset(toPointer<void>(address), 0, size);
        }
        mprotect(toPointer<void>(address), size, PROT_NONE);
        mprotect(toPointer<void>(mirror), size, PROT_NONE);
    }

    void AddressReservation::release() noexcept
    {
        if (m_Size != 0)
        {
            unmapAt(m_Base, m_Size);
            TitleArena::unclaim(m_Base);
            if (m_Mirror)
            {
                unmapAt(m_Mirror, m_Size);
                TitleArena::unclaim(m_Mirror);
            }
            m_Size = 0;
        }
        if (m_Backing != NoBacking)
        {
            close(static_cast<int>(m_Backing));
            m_Backing = NoBacking;
        }
    }
}
