#include "guest/Reservation.hpp"
#include "guest/Arena.hpp"

#include <cerrno>
#include <cstring>
#include <format>
#include <sys/mman.h>
#include <unistd.h>

namespace bjit::guest
{
    namespace
    {
        /// Whether a range can be reserved: not empty, and aligned to the granularity.
        ///
        /// @param base Where it starts.
        /// @param size Its size.
        /// @return True where it can.
        bool IsAligned(Address base, std::size_t size)
        {
            return size != 0 && base % Reservation::GetGranularity() == 0 && size % Reservation::GetGranularity() == 0;
        }

        /// Maps a range at exactly its address, inaccessible. With based addressing the range is
        /// claimed, and the mapping replaces the arena's.
        ///
        /// @param base Where it starts.
        /// @param size Its size.
        /// @param flags The mmap flags.
        /// @param file The memory object to map, or -1.
        /// @return Nothing, AddressInUse where something is mapped there, or OutOfMemory.
        Result<void> MapAt(Address base, std::size_t size, int flags, int file)
        {
            if (Arena::IsBased())
            {
                flags |= MAP_FIXED;
            }
#ifdef MAP_FIXED_NOREPLACE
            else
            {
                flags |= MAP_FIXED_NOREPLACE;
            }
#endif
            void* requested = ToPointer<void>(base);
            void* mapped = mmap(requested, size, PROT_NONE, flags, file, 0);
            if (mapped == MAP_FAILED)
            {
                const int error = errno;
                return Fail(error == EEXIST ? ErrorCode::AddressInUse : ErrorCode::OutOfMemory, std::format("cannot reserve {:#x}+{:#x}: {}", base, size, std::strerror(error)));
            }
            // Kernels without MAP_FIXED_NOREPLACE treat the address as a hint.
            if (mapped != requested)
            {
                munmap(mapped, size);
                return Fail(ErrorCode::AddressInUse, std::format("cannot reserve {:#x}+{:#x}: range is in use", base, size));
            }
            return {};
        }

        /// Creates an anonymous memory object, which reads as zeros until written.
        ///
        /// @param size Its size.
        /// @return Its file descriptor, or -1 with errno set.
        int CreateMemoryObject(std::size_t size)
        {
            const int file = memfd_create("bjit-guest-memory", MFD_CLOEXEC);
            if (file >= 0 && ftruncate(file, static_cast<off_t>(size)) != 0)
            {
                close(file);
                return -1;
            }
            return file;
        }

        /// Gives a range back: to the arena with based addressing, else to the system.
        ///
        /// @param base Where it starts.
        /// @param size Its size.
        void UnmapAt(Address base, std::size_t size) noexcept
        {
            if (Arena::IsBased())
            {
                mmap(ToPointer<void>(base), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            }
            else
            {
                munmap(ToPointer<void>(base), size);
            }
        }
    }

    Result<std::uintptr_t> Arena::ReserveArena(std::uintptr_t preferred)
    {
        constexpr int Flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
        void* wanted = reinterpret_cast<void*>(preferred - GuardBelow);
        if (void* placed = mmap(wanted, Span, PROT_NONE, Flags, -1, 0); placed == wanted)
        {
            return preferred;
        }
        else if (placed != MAP_FAILED)
        {
            munmap(placed, Span);
        }
        // Enough to align the arena and its guards within.
        const std::uint64_t mapped = Span + GuestSize;
        void* raw = mmap(nullptr, mapped, PROT_NONE, Flags, -1, 0);
        if (raw == MAP_FAILED)
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot reserve {:#x} bytes for guest memory: {}", mapped, std::strerror(errno)));
        }
        const auto start = reinterpret_cast<std::uintptr_t>(raw);
        const std::uintptr_t base = (start + GuardBelow + GuestSize - 1) & ~(GuestSize - 1);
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

    Result<void> Arena::Carve(std::uintptr_t, std::uint64_t)
    {
        // A reservation's mappings replace the arena's in place.
        return {};
    }

    void Arena::Restore(std::uintptr_t, std::uint64_t) noexcept
    {
    }

#if defined(__aarch64__)
    bool Arena::HasIdentityGuard() noexcept
    {
        // Keep this guard for the lifetime of the translations. A hint
        // can never replace a mapping belonging to the embedding process.
        static const bool guarded = []
        {
            void* wanted = reinterpret_cast<void*>(GuestSize);
            void* placed = mmap(wanted, FieldLimit, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (placed == wanted)
                return true;
            if (placed != MAP_FAILED)
                munmap(placed, FieldLimit);
            return false;
        }();
        return guarded;
    }
#endif

    bool Arena::IsIdentityFree(Address base, std::size_t size) noexcept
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

    Result<Reservation> Reservation::Reserve(Address base, std::size_t size)
    {
        if (!IsAligned(base, size))
        {
            return Fail(ErrorCode::InvalidImage, std::format("range {:#x}+{:#x} is not page aligned", base, size));
        }
        if (auto claimed = Arena::Claim(base, size); !claimed)
        {
            return std::unexpected(std::move(claimed.error()));
        }
        if (auto mapped = MapAt(base, size, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1); !mapped)
        {
            Arena::Unclaim(base);
            return std::unexpected(std::move(mapped.error()));
        }
        return Reservation(base, size);
    }

    Result<Reservation> Reservation::ReserveMirrored(Address base, Address mirror, std::size_t size)
    {
        if (!IsAligned(base, size) || !IsAligned(mirror, size) || (base < mirror ? mirror - base : base - mirror) < size)
        {
            return Fail(ErrorCode::InvalidArgument, std::format("cannot mirror {:#x}+{:#x} at {:#x}", base, size, mirror));
        }
        if (auto claimed = Arena::Claim(base, size); !claimed)
        {
            return std::unexpected(std::move(claimed.error()));
        }
        if (auto claimed = Arena::Claim(mirror, size); !claimed)
        {
            Arena::Unclaim(base);
            return std::unexpected(std::move(claimed.error()));
        }
        const auto unclaim = [&]
        {
            Arena::Unclaim(base);
            Arena::Unclaim(mirror);
        };
        const int file = CreateMemoryObject(size);
        if (file < 0)
        {
            const int error = errno;
            unclaim();
            return Fail(ErrorCode::OutOfMemory, std::format("cannot create memory for {:#x}+{:#x}: {}", base, size, std::strerror(error)));
        }
        if (auto mapped = MapAt(base, size, MAP_SHARED, file); !mapped)
        {
            close(file);
            unclaim();
            return std::unexpected(std::move(mapped.error()));
        }
        if (auto mapped = MapAt(mirror, size, MAP_SHARED, file); !mapped)
        {
            UnmapAt(base, size);
            close(file);
            unclaim();
            return std::unexpected(std::move(mapped.error()));
        }
        return Reservation(base, size, mirror, file);
    }

    std::size_t Reservation::GetGranularity() noexcept
    {
        return GetPageSize();
    }

    std::size_t Reservation::GetPageSize() noexcept
    {
        static const std::size_t HostPageSize = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        return HostPageSize;
    }

    Result<void> Reservation::CommitPages(Address address, std::size_t bytes)
    {
        for (const Address view : { address, mirror ? address - base + mirror : Address(0) })
        {
            if (view && mprotect(ToPointer<void>(view), bytes, PROT_READ | PROT_WRITE) != 0)
            {
                return Fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: {}", view, bytes, std::strerror(errno)));
            }
        }
        return {};
    }

    void Reservation::DecommitPages(Address address, std::size_t bytes) noexcept
    {
        if (!mirror)
        {
            // Replacing the pages discards their contents and keeps the range reserved.
            mmap(ToPointer<void>(address), bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            return;
        }
        // The memory object gives the pages back, and they read as zeros once committed again.
        const Address mirrorView = address - base + mirror;
#ifdef __linux__
        if (madvise(ToPointer<void>(address), bytes, MADV_REMOVE) != 0)
#endif
        {
            mprotect(ToPointer<void>(address), bytes, PROT_READ | PROT_WRITE);
            std::memset(ToPointer<void>(address), 0, bytes);
        }
        mprotect(ToPointer<void>(address), bytes, PROT_NONE);
        mprotect(ToPointer<void>(mirrorView), bytes, PROT_NONE);
    }

    void Reservation::Release() noexcept
    {
        if (size != 0)
        {
            UnmapAt(base, size);
            Arena::Unclaim(base);
            if (mirror)
            {
                UnmapAt(mirror, size);
                Arena::Unclaim(mirror);
            }
            size = 0;
        }
        if (backing != NoBacking)
        {
            close(static_cast<int>(backing));
            backing = NoBacking;
        }
    }
}
