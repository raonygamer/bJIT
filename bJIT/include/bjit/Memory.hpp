#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace bjit::magnum
{
    class EntryCounterTable;
}

namespace bjit
{
    // A guest address.
    using Address = std::uint32_t;

    // Where guest memory lives in the process. Identity: at the guest's own addresses,
    // below 4 GB, so that guest addresses are process addresses. Based: in 4 GB reserved
    // anywhere, aligned to 4 GB, so that a guest address is the low 32 bits of the process
    // address; for hosts whose low 4 GB are not free, such as Wine, which maps its own
    // structures where guests load. Automatic: identity where the guest's image can be
    // placed at its address, based otherwise, decided when the image is loaded.
    enum class GuestAddressing
    {
        Automatic,
        Identity,
        Based
    };

    // Chooses how guest memory is placed, for the whole process. Fails with AlreadyLoaded
    // once guest memory is reserved.
    BJIT_API Result<void> setGuestAddressing(GuestAddressing addressing);

    // The placement in use: Automatic until it is decided.
    BJIT_API GuestAddressing guestAddressing() noexcept;

    // Where guest address 0 is in the process: 0 with identity addressing.
    class GuestSpace
    {
    public:
        static std::uintptr_t base() noexcept
        {
            return s_Base;
        }

    private:
        friend class GuestArena;
        BJIT_API static std::uintptr_t s_Base;
    };

    template <typename T>
    T* toPointer(Address address) noexcept
    {
        return reinterpret_cast<T*>(GuestSpace::base() + address);
    }

    // Only valid for guest memory.
    inline Address toAddress(const void* pointer) noexcept
    {
        return static_cast<Address>(reinterpret_cast<std::uintptr_t>(pointer) - GuestSpace::base());
    }

    // A range of guest memory.
    struct AddressRange
    {
        Address Start = 0;
        std::uint32_t Size = 0;

        friend bool operator==(const AddressRange&, const AddressRange&) = default;
    };

    // Which pages of guest memory were written: a byte for each 4 KB page of the 4 GB,
    // nonzero once the page is written. Translated code marks the pages of each store, and
    // host code those it writes through store or reports through note. Write tracking
    // takes the marks; see Recompiler::trackGuestWrites.
    class GuestWrites
    {
    public:
        static constexpr std::uint32_t PageShift = 12;
        // A byte for each page.
        static constexpr std::size_t MapSize = std::size_t{ 1 } << (32 - PageShift);

        // Reports that host code wrote [address, address + size) other than through store:
        // copied into guest memory, or had the host's kernel read a file into it. Called
        // after the write. Thread-safe.
        static void note(Address address, std::uint32_t size) noexcept
        {
            if (size == 0)
            {
                return;
            }
            const std::uint64_t first = address >> PageShift;
            const std::uint64_t last = std::min<std::uint64_t>((std::uint64_t(address) + size - 1) >> PageShift, MapSize - 1);
            for (std::uint64_t page = first; page <= last; page++)
            {
                std::atomic_ref(s_Marks.Pages[page]).store(Written, std::memory_order_release);
            }
        }

        // A written page's mark.
        static constexpr std::uint8_t Written = 1;

    private:
        friend class WriteWatch;
        friend class ExecutionStubTable;
        friend class magnum::EntryCounterTable;

        // The map, placed so that its address is PageShift modulo 32: translated code
        // holds it in a register that SHRX also takes its count from. See WriteMarks.hpp.
        // Trail is no page's mark: code that marks the page of a store's last byte
        // without a branch marks it where the store runs past the 4 GB.
        struct Map
        {
            std::uint8_t Lead[PageShift];
            std::uint8_t Pages[MapSize];
            std::uint8_t Trail;
        };

        alignas(64) BJIT_API static Map s_Marks;
    };

    // Guest data is not necessarily aligned for the host type.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    T load(Address address) noexcept
    {
        T value;
        std::memcpy(&value, toPointer<const void>(address), sizeof(T));
        return value;
    }

    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void store(Address address, const T& value) noexcept
    {
        std::memcpy(toPointer<void>(address), &value, sizeof(T));
        GuestWrites::note(address, sizeof(T));
    }

    // A pointer field in a guest layout: always 32 bits, unlike a native pointer.
    template <typename T>
    struct Pointer32
    {
        Address Value;

        T* get() const noexcept
        {
            return toPointer<T>(Value);
        }

        T* operator->() const noexcept
        {
            return get();
        }

        explicit operator bool() const noexcept
        {
            return Value != 0;
        }
    };

    static_assert(sizeof(Pointer32<int>) == 4);
}
