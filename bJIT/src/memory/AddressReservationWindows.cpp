#include "memory/AddressReservation.hpp"

#include <format>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    Result<AddressReservation> AddressReservation::reserve(Address base, std::size_t size)
    {
        if (size == 0 || base % granularity() != 0 || size % granularity() != 0)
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
        if (!VirtualAlloc(toPointer<void>(address), size, MEM_COMMIT, PAGE_READWRITE))
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: error {}", address, size, GetLastError()));
        }
        return {};
    }

    void AddressReservation::decommit(Address address, std::size_t size) noexcept
    {
        VirtualFree(toPointer<void>(address), size, MEM_DECOMMIT);
    }

    void AddressReservation::release() noexcept
    {
        if (m_Size != 0)
        {
            VirtualFree(toPointer<void>(m_Base), 0, MEM_RELEASE);
            m_Size = 0;
        }
    }
}
