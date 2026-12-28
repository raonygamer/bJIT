#include "guest/Reservation.hpp"
#include "guest/Arena.hpp"

#include <cstring>
#include <format>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

namespace bjit::guest
{
    namespace
    {
        bool IsAligned(Address base, std::size_t size)
        {
            return size != 0 && base % Reservation::GetGranularity() == 0 && size % Reservation::GetGranularity() == 0;
        }

        /// The placeholder functions based addressing needs, from Windows 10 1803 on: looked up
        /// rather than linked, so that an older system still runs guests at identity addresses.
        struct Placeholders
        {
            /// VirtualAlloc2's type.
            using VirtualAlloc2Function = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
            /// MapViewOfFile3's type.
            using MapViewOfFile3Function = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
            /// UnmapViewOfFile2's type.
            using UnmapViewOfFile2Function = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

            /// VirtualAlloc2, or null.
            VirtualAlloc2Function Allocate2 = nullptr;
            /// MapViewOfFile3, or null.
            MapViewOfFile3Function MapView3 = nullptr;
            /// UnmapViewOfFile2, or null.
            UnmapViewOfFile2Function UnmapView2 = nullptr;

            /// @return Whether all three were found.
            bool IsAvailable() const noexcept
            {
                return Allocate2 && MapView3 && UnmapView2;
            }
        };

        /// @return The placeholder functions, looked up once.
        const Placeholders& GetPlaceholders() noexcept
        {
            static const Placeholders Found = []
            {
                Placeholders functions;
                if (HMODULE module = GetModuleHandleW(L"kernelbase.dll"))
                {
                    functions.Allocate2 = reinterpret_cast<Placeholders::VirtualAlloc2Function>(reinterpret_cast<void*>(GetProcAddress(module, "VirtualAlloc2")));
                    functions.MapView3 = reinterpret_cast<Placeholders::MapViewOfFile3Function>(reinterpret_cast<void*>(GetProcAddress(module, "MapViewOfFile3")));
                    functions.UnmapView2 = reinterpret_cast<Placeholders::UnmapViewOfFile2Function>(reinterpret_cast<void*>(GetProcAddress(module, "UnmapViewOfFile2")));
                }
                return functions;
            }();
            return Found;
        }

        /// Classifies a failure to map memory.
        ///
        /// @param error The system's error.
        /// @return OutOfMemory where memory ran out, AddressInUse otherwise.
        ErrorCode ToErrorCode(DWORD error) noexcept
        {
            return error == ERROR_NOT_ENOUGH_MEMORY || error == ERROR_COMMITMENT_LIMIT ? ErrorCode::OutOfMemory : ErrorCode::AddressInUse;
        }

        /// Maps a view of a section at an address, replacing the arena's placeholder there with
        /// based addressing.
        ///
        /// @param section The section.
        /// @param base Where to map it.
        /// @param size How much of it to map.
        /// @return Where it was mapped, or null.
        void* MapView(HANDLE section, Address base, std::size_t size) noexcept
        {
            if (Arena::IsBased())
            {
                return GetPlaceholders().MapView3(section, GetCurrentProcess(), ToPointer<void>(base), 0, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
            }
            return MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, size, ToPointer<void>(base));
        }

        /// Unmaps a view, leaving the arena's placeholder in its place with based addressing.
        ///
        /// @param base Where the view starts.
        void UnmapView(Address base) noexcept
        {
            if (Arena::IsBased())
            {
                GetPlaceholders().UnmapView2(GetCurrentProcess(), ToPointer<void>(base), MEM_PRESERVE_PLACEHOLDER);
            }
            else
            {
                UnmapViewOfFile(ToPointer<void>(base));
            }
        }
    }

    Result<std::uintptr_t> Arena::ReserveArena(std::uintptr_t preferred)
    {
        const Placeholders& functions = GetPlaceholders();
        if (!functions.IsAvailable())
        {
            return Fail(ErrorCode::Unsupported, "based guest addressing needs Windows 10 version 1803 or later");
        }
        if (functions.Allocate2(GetCurrentProcess(), reinterpret_cast<void*>(preferred - GuardBelow), Span, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
        {
            return preferred;
        }
        // Enough to align the arena and its guards within, as one placeholder; the parts
        // outside them are split off and released.
        const std::uint64_t span = Span;
        const std::uint64_t reserved = span + GuestSize;
        void* raw = functions.Allocate2(GetCurrentProcess(), nullptr, reserved, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
        if (!raw)
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot reserve {:#x} bytes for guest memory: error {}", reserved, GetLastError()));
        }
        const auto start = reinterpret_cast<std::uintptr_t>(raw);
        const std::uintptr_t base = (start + GuardBelow + GuestSize - 1) & ~(GuestSize - 1);
        const std::uintptr_t first = base - GuardBelow;
        const std::uintptr_t last = first + span;
        if (first > start)
        {
            VirtualFree(raw, first - start, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            VirtualFree(raw, 0, MEM_RELEASE);
        }
        if (start + reserved > last)
        {
            VirtualFree(reinterpret_cast<void*>(last), start + reserved - last, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            VirtualFree(reinterpret_cast<void*>(last), 0, MEM_RELEASE);
        }
        return base;
    }

    Result<void> Arena::Carve(std::uintptr_t start, std::uint64_t size)
    {
        // VirtualQuery reports only the suffix starting at the queried page. A range
        // ending at the next mapping may still need splitting from its left neighbour.
        MEMORY_BASIC_INFORMATION region;
        if (VirtualQuery(reinterpret_cast<void*>(start), &region, sizeof(region)) != sizeof(region))
        {
            return Fail(ErrorCode::AddressInUse, std::format("cannot query guest memory at {:#x}: error {}", start, GetLastError()));
        }
        const auto regionStart = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
        if (regionStart == start && region.RegionSize == size)
        {
            return {};
        }
        if (!VirtualFree(reinterpret_cast<void*>(start), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        {
            return Fail(ErrorCode::AddressInUse, std::format("cannot split guest memory at {:#x}+{:#x}: error {}", start, size, GetLastError()));
        }
        return {};
    }

    void Arena::Restore(std::uintptr_t start, std::uint64_t size) noexcept
    {
        // Fails where the range is a single placeholder already, which is what it is for.
        VirtualFree(reinterpret_cast<void*>(start), size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    }

    bool Arena::IsIdentityFree(Address base, std::size_t size) noexcept
    {
        std::uintptr_t address = base;
        const std::uintptr_t end = address + size;
        while (address < end)
        {
            MEMORY_BASIC_INFORMATION region;
            if (VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region)) != sizeof(region) || region.State != MEM_FREE)
            {
                return false;
            }
            address = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
        }
        return true;
    }

    Result<Reservation> Reservation::Reserve(Address base, std::size_t size)
    {
        if (!IsAligned(base, size))
        {
            return Fail(ErrorCode::InvalidImage, std::format("range {:#x}+{:#x} is not aligned to the allocation granularity", base, size));
        }
        if (auto claimed = Arena::Claim(base, size); !claimed)
        {
            return std::unexpected(std::move(claimed.error()));
        }
        void* requested = ToPointer<void>(base);
        void* mapped = Arena::IsBased() ? GetPlaceholders().Allocate2(GetCurrentProcess(), requested, size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) : VirtualAlloc(requested, size, MEM_RESERVE, PAGE_NOACCESS);
        if (mapped != requested)
        {
            const DWORD error = GetLastError();
            if (mapped)
            {
                VirtualFree(mapped, 0, MEM_RELEASE);
            }
            Arena::Unclaim(base);
            return Fail(ToErrorCode(error), std::format("cannot reserve {:#x}+{:#x}: error {}", base, size, error));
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
        // A pagefile-backed section whose pages are committed as they are used.
        const auto total = static_cast<std::uint64_t>(size);
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, static_cast<DWORD>(total >> 32), static_cast<DWORD>(total), nullptr);
        if (!section)
        {
            const DWORD error = GetLastError();
            unclaim();
            return Fail(ErrorCode::OutOfMemory, std::format("cannot create memory for {:#x}+{:#x}: error {}", base, size, error));
        }
        void* first = MapView(section, base, size);
        void* second = first ? MapView(section, mirror, size) : nullptr;
        if (!first || !second)
        {
            const DWORD error = GetLastError();
            if (first)
            {
                UnmapView(base);
            }
            CloseHandle(section);
            unclaim();
            return Fail(ToErrorCode(error), std::format("cannot mirror {:#x}+{:#x} at {:#x}: error {}", base, size, mirror, error));
        }
        return Reservation(base, size, mirror, reinterpret_cast<std::intptr_t>(section));
    }

    std::size_t Reservation::GetGranularity() noexcept
    {
        static const std::size_t HostGranularity = []
        {
            SYSTEM_INFO info;
            GetSystemInfo(&info);
            return static_cast<std::size_t>(info.dwAllocationGranularity);
        }();
        return HostGranularity;
    }

    std::size_t Reservation::GetPageSize() noexcept
    {
        static const std::size_t HostPageSize = []
        {
            SYSTEM_INFO info;
            GetSystemInfo(&info);
            return static_cast<std::size_t>(info.dwPageSize);
        }();
        return HostPageSize;
    }

    Result<void> Reservation::CommitPages(Address address, std::size_t bytes)
    {
        // A section's pages, once committed through one view, are committed in every view.
        if (!VirtualAlloc(ToPointer<void>(address), bytes, MEM_COMMIT, PAGE_READWRITE))
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: error {}", address, bytes, GetLastError()));
        }
        return {};
    }

    void Reservation::DecommitPages(Address address, std::size_t bytes) noexcept
    {
        if (!mirror)
        {
            VirtualFree(ToPointer<void>(address), bytes, MEM_DECOMMIT);
            return;
        }
        // A section's pages cannot be decommitted while it is mapped: they stay committed,
        // cleared, so that they read as zeros when committed again.
        std::memset(ToPointer<void>(address), 0, bytes);
    }

    void Reservation::Release() noexcept
    {
        if (size != 0)
        {
            if (mirror)
            {
                UnmapView(base);
                UnmapView(mirror);
                Arena::Unclaim(mirror);
            }
            else if (Arena::IsBased())
            {
                VirtualFree(ToPointer<void>(base), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            }
            else
            {
                VirtualFree(ToPointer<void>(base), 0, MEM_RELEASE);
            }
            Arena::Unclaim(base);
            size = 0;
        }
        if (backing != NoBacking)
        {
            CloseHandle(reinterpret_cast<HANDLE>(backing));
            backing = NoBacking;
        }
    }
}
