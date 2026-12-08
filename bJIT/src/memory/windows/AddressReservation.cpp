#include "memory/AddressReservation.hpp"
#include "memory/TitleArena.hpp"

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

namespace bjit
{
    namespace
    {
        bool aligned(Address base, std::size_t size)
        {
            return size != 0 && base % AddressReservation::granularity() == 0 && size % AddressReservation::granularity() == 0;
        }

        // The placeholder functions based addressing needs, from Windows 10 1803 on: looked up
        // rather than linked, so that an older system still runs titles at identity addresses.
        struct Placeholders
        {
            using VirtualAlloc2Function = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
            using MapViewOfFile3Function = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
            using UnmapViewOfFile2Function = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

            VirtualAlloc2Function virtualAlloc2 = nullptr;
            MapViewOfFile3Function mapViewOfFile3 = nullptr;
            UnmapViewOfFile2Function unmapViewOfFile2 = nullptr;

            bool available() const noexcept
            {
                return virtualAlloc2 && mapViewOfFile3 && unmapViewOfFile2;
            }
        };

        const Placeholders& placeholders() noexcept
        {
            static const Placeholders s_Placeholders = []
            {
                Placeholders functions;
                if (HMODULE module = GetModuleHandleW(L"kernelbase.dll"))
                {
                    functions.virtualAlloc2 = reinterpret_cast<Placeholders::VirtualAlloc2Function>(reinterpret_cast<void*>(GetProcAddress(module, "VirtualAlloc2")));
                    functions.mapViewOfFile3 = reinterpret_cast<Placeholders::MapViewOfFile3Function>(reinterpret_cast<void*>(GetProcAddress(module, "MapViewOfFile3")));
                    functions.unmapViewOfFile2 = reinterpret_cast<Placeholders::UnmapViewOfFile2Function>(reinterpret_cast<void*>(GetProcAddress(module, "UnmapViewOfFile2")));
                }
                return functions;
            }();
            return s_Placeholders;
        }

        ErrorCode errorCode(DWORD error) noexcept
        {
            return error == ERROR_NOT_ENOUGH_MEMORY || error == ERROR_COMMITMENT_LIMIT ? ErrorCode::OutOfMemory : ErrorCode::AddressInUse;
        }

        // Maps a view of section at base, replacing the arena's placeholder there with based
        // addressing.
        void* mapView(HANDLE section, Address base, std::size_t size) noexcept
        {
            if (TitleArena::based())
            {
                return placeholders().mapViewOfFile3(section, GetCurrentProcess(), toPointer<void>(base), 0, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
            }
            return MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, size, toPointer<void>(base));
        }

        // Unmaps a view, leaving the arena's placeholder in its place with based addressing.
        void unmapView(Address base) noexcept
        {
            if (TitleArena::based())
            {
                placeholders().unmapViewOfFile2(GetCurrentProcess(), toPointer<void>(base), MEM_PRESERVE_PLACEHOLDER);
            }
            else
            {
                UnmapViewOfFile(toPointer<void>(base));
            }
        }
    }

    Result<std::uintptr_t> TitleArena::reserveArena(std::uintptr_t preferred)
    {
        const Placeholders& functions = placeholders();
        if (!functions.available())
        {
            return fail(ErrorCode::Unsupported, "based title addressing needs Windows 10 version 1803 or later");
        }
        if (functions.virtualAlloc2(GetCurrentProcess(), reinterpret_cast<void*>(preferred - GuardBelow), Span, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
        {
            return preferred;
        }
        // Enough to align the arena and its guards within, as one placeholder; the parts
        // outside them are split off and released.
        const std::uint64_t span = Span;
        const std::uint64_t reserved = span + TitleSize;
        void* raw = functions.virtualAlloc2(GetCurrentProcess(), nullptr, reserved, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
        if (!raw)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot reserve {:#x} bytes for title memory: error {}", reserved, GetLastError()));
        }
        const auto start = reinterpret_cast<std::uintptr_t>(raw);
        const std::uintptr_t base = (start + GuardBelow + TitleSize - 1) & ~(TitleSize - 1);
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

    Result<void> TitleArena::carve(std::uintptr_t start, std::uint64_t size)
    {
        // Splits the range off as its own placeholder. Where it is one already, the split
        // fails and is not needed.
        MEMORY_BASIC_INFORMATION region;
        if (VirtualQuery(reinterpret_cast<void*>(start), &region, sizeof(region)) != sizeof(region))
        {
            return fail(ErrorCode::AddressInUse, std::format("cannot query title memory at {:#x}: error {}", start, GetLastError()));
        }
        const auto regionStart = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        if (regionStart == start && region.RegionSize == size)
        {
            return {};
        }
        if (!VirtualFree(reinterpret_cast<void*>(start), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        {
            return fail(ErrorCode::AddressInUse, std::format("cannot split title memory at {:#x}+{:#x}: error {}", start, size, GetLastError()));
        }
        return {};
    }

    void TitleArena::restore(std::uintptr_t start, std::uint64_t size) noexcept
    {
        // Fails where the range is a single placeholder already, which is what it is for.
        VirtualFree(reinterpret_cast<void*>(start), size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    }

    bool TitleArena::identityFree(Address base, std::size_t size) noexcept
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

    Result<AddressReservation> AddressReservation::reserve(Address base, std::size_t size)
    {
        if (!aligned(base, size))
        {
            return fail(ErrorCode::InvalidImage, std::format("range {:#x}+{:#x} is not aligned to the allocation granularity", base, size));
        }
        if (auto claimed = TitleArena::claim(base, size); !claimed)
        {
            return std::unexpected(std::move(claimed.error()));
        }
        void* requested = toPointer<void>(base);
        void* mapped = TitleArena::based() ? placeholders().virtualAlloc2(GetCurrentProcess(), requested, size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) : VirtualAlloc(requested, size, MEM_RESERVE, PAGE_NOACCESS);
        if (mapped != requested)
        {
            const DWORD error = GetLastError();
            if (mapped)
            {
                VirtualFree(mapped, 0, MEM_RELEASE);
            }
            TitleArena::unclaim(base);
            return fail(errorCode(error), std::format("cannot reserve {:#x}+{:#x}: error {}", base, size, error));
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
        // A pagefile-backed section whose pages are committed as they are used.
        const auto total = static_cast<std::uint64_t>(size);
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, static_cast<DWORD>(total >> 32), static_cast<DWORD>(total), nullptr);
        if (!section)
        {
            const DWORD error = GetLastError();
            unclaim();
            return fail(ErrorCode::OutOfMemory, std::format("cannot create memory for {:#x}+{:#x}: error {}", base, size, error));
        }
        void* first = mapView(section, base, size);
        void* second = first ? mapView(section, mirror, size) : nullptr;
        if (!first || !second)
        {
            const DWORD error = GetLastError();
            if (first)
            {
                unmapView(base);
            }
            CloseHandle(section);
            unclaim();
            return fail(errorCode(error), std::format("cannot mirror {:#x}+{:#x} at {:#x}: error {}", base, size, mirror, error));
        }
        return AddressReservation(base, size, mirror, reinterpret_cast<std::intptr_t>(section));
    }

    std::size_t AddressReservation::granularity() noexcept
    {
        static const std::size_t s_Granularity = []
        {
            SYSTEM_INFO info;
            GetSystemInfo(&info);
            return static_cast<std::size_t>(info.dwAllocationGranularity);
        }();
        return s_Granularity;
    }

    std::size_t AddressReservation::pageSize() noexcept
    {
        static const std::size_t s_PageSize = []
        {
            SYSTEM_INFO info;
            GetSystemInfo(&info);
            return static_cast<std::size_t>(info.dwPageSize);
        }();
        return s_PageSize;
    }

    Result<void> AddressReservation::commitHostPages(Address address, std::size_t size)
    {
        // A section's pages, once committed through one view, are committed in every view.
        if (!VirtualAlloc(toPointer<void>(address), size, MEM_COMMIT, PAGE_READWRITE))
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: error {}", address, size, GetLastError()));
        }
        return {};
    }

    void AddressReservation::decommitHostPages(Address address, std::size_t size) noexcept
    {
        if (!m_Mirror)
        {
            VirtualFree(toPointer<void>(address), size, MEM_DECOMMIT);
            return;
        }
        // A section's pages cannot be decommitted while it is mapped: they stay committed,
        // cleared, so that they read as zeros when committed again.
        std::memset(toPointer<void>(address), 0, size);
    }

    void AddressReservation::release() noexcept
    {
        if (m_Size != 0)
        {
            if (m_Mirror)
            {
                unmapView(m_Base);
                unmapView(m_Mirror);
                TitleArena::unclaim(m_Mirror);
            }
            else if (TitleArena::based())
            {
                VirtualFree(toPointer<void>(m_Base), m_Size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            }
            else
            {
                VirtualFree(toPointer<void>(m_Base), 0, MEM_RELEASE);
            }
            TitleArena::unclaim(m_Base);
            m_Size = 0;
        }
        if (m_Backing != NoBacking)
        {
            CloseHandle(reinterpret_cast<HANDLE>(m_Backing));
            m_Backing = NoBacking;
        }
    }
}
