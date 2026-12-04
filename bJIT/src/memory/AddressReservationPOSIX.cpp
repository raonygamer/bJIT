#include "memory/AddressReservation.hpp"

#include <cerrno>
#include <cstring>
#include <format>
#include <sys/mman.h>
#include <unistd.h>

namespace bjit
{
    Result<AddressReservation> AddressReservation::reserve(Address base, std::size_t size)
    {
        if (size == 0 || base % granularity() != 0 || size % granularity() != 0)
        {
            return fail(ErrorCode::InvalidImage, std::format("range {:#x}+{:#x} is not page aligned", base, size));
        }
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
        flags |= MAP_FIXED_NOREPLACE;
#endif
        void* requested = toPointer<void>(base);
        void* mapped = mmap(requested, size, PROT_NONE, flags, -1, 0);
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
        return AddressReservation(base, size);
    }

    std::size_t AddressReservation::granularity() noexcept
    {
        static const std::size_t s_PageSize = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        return s_PageSize;
    }

    Result<void> AddressReservation::commit(Address address, std::size_t size)
    {
        if (mprotect(toPointer<void>(address), size, PROT_READ | PROT_WRITE) != 0)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot commit {:#x}+{:#x}: {}", address, size, std::strerror(errno)));
        }
        return {};
    }

    void AddressReservation::decommit(Address address, std::size_t size) noexcept
    {
        // Replacing the pages discards their contents and keeps the range reserved.
        mmap(toPointer<void>(address), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }

    void AddressReservation::release() noexcept
    {
        if (m_Size != 0)
        {
            munmap(toPointer<void>(m_Base), m_Size);
            m_Size = 0;
        }
    }
}
