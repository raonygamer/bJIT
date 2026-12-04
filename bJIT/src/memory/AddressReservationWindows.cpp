#include "memory/AddressReservation.hpp"

#include <cstring>
#include <format>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    namespace
    {
        bool aligned(Address base, std::size_t size)
        {
            return size != 0 && base % AddressReservation::granularity() == 0 && size % AddressReservation::granularity() == 0;
        }
    }

    Result<AddressReservation> AddressReservation::reserve(Address base, std::size_t size)
    {
        if (!aligned(base, size))
        {
            return fail(ErrorCode::InvalidImage, std::format("range {:#x}+{:#x} is not aligned to the allocation granularity", base, size));
        }
        void* requested = toPointer<void>(base);
        void* mapped = VirtualAlloc(requested, size, MEM_RESERVE, PAGE_NOACCESS);
        if (mapped != requested)
        {
            const DWORD error = GetLastError();
            if (mapped)
            {
                VirtualFree(mapped, 0, MEM_RELEASE);
            }
            return fail(error == ERROR_NOT_ENOUGH_MEMORY ? ErrorCode::OutOfMemory : ErrorCode::AddressInUse, std::format("cannot reserve {:#x}+{:#x}: error {}", base, size, error));
        }
        return AddressReservation(base, size);
    }

    Result<AddressReservation> AddressReservation::reserveMirrored(Address base, Address mirror, std::size_t size)
    {
        if (!aligned(base, size) || !aligned(mirror, size) || (base < mirror ? mirror - base : base - mirror) < size)
        {
            return fail(ErrorCode::InvalidArgument, std::format("cannot mirror {:#x}+{:#x} at {:#x}", base, size, mirror));
        }
        // A pagefile-backed section whose pages are committed as they are used.
        const auto total = static_cast<std::uint64_t>(size);
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, static_cast<DWORD>(total >> 32), static_cast<DWORD>(total), nullptr);
        if (!section)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot create memory for {:#x}+{:#x}: error {}", base, size, GetLastError()));
        }
        void* first = MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, size, toPointer<void>(base));
        void* second = first ? MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, size, toPointer<void>(mirror)) : nullptr;
        if (!first || !second)
        {
            const DWORD error = GetLastError();
            if (first)
            {
                UnmapViewOfFile(first);
            }
            CloseHandle(section);
            return fail(error == ERROR_NOT_ENOUGH_MEMORY ? ErrorCode::OutOfMemory : ErrorCode::AddressInUse, std::format("cannot mirror {:#x}+{:#x} at {:#x}: error {}", base, size, mirror, error));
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

    Result<void> AddressReservation::commit(Address address, std::size_t size)
    {
        // A section's pages, once committed through one view, are committed in every view.
        if (!VirtualAlloc(toPointer<void>(address), size, MEM_COMMIT, PAGE_READWRITE))
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: error {}", address, size, GetLastError()));
        }
        return {};
    }

    void AddressReservation::decommit(Address address, std::size_t size) noexcept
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
                UnmapViewOfFile(toPointer<void>(m_Base));
                UnmapViewOfFile(toPointer<void>(m_Mirror));
            }
            else
            {
                VirtualFree(toPointer<void>(m_Base), 0, MEM_RELEASE);
            }
            m_Size = 0;
        }
        if (m_Backing != NoBacking)
        {
            CloseHandle(reinterpret_cast<HANDLE>(m_Backing));
            m_Backing = NoBacking;
        }
    }
}
