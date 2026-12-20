#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace bjit::execute
{
    class StubTable;
}

/// The guest's side of the process: its addresses, where its memory is, and how host code
/// reads and writes it.
namespace bjit::guest
{
    /// A guest address: 32 bits, as the Xbox's processor has.
    using Address = std::uint32_t;

    /// The Xbox's 4 KB page size, independent of the host mapping granularity.
    constexpr std::uint32_t PageSize = 0x1000;

    /// Where guest memory is in the process.
    enum class Addressing
    {
        /// Identity where the image's range is free at its own addresses, Based otherwise,
        /// decided when the image is loaded.
        Automatic,
        /// At the guest's own addresses, below 4 GB, so that a guest address is the
        /// process address.
        Identity,
        /// In 4 GB reserved elsewhere and aligned to 4 GB, so that a guest address is the
        /// low 32 bits of the process address. For hosts whose low 4 GB are not free, such
        /// as Wine, which maps its own structures where guests load.
        Based,
    };

    /// Chooses where guest memory is, for the whole process.
    ///
    /// @param addressing The choice.
    /// @return Nothing, or AlreadyLoaded once guest memory is reserved, or the error of
    ///         reserving the arena for Based.
    BJIT_API Result<void> SetAddressing(Addressing addressing);

    /// @return Where guest memory is: Automatic until it is decided.
    BJIT_API Addressing GetAddressing() noexcept;

    /// Holds where guest address 0 is in the process, which only Arena sets.
    class Space
    {
        friend class Arena;
        friend std::uintptr_t GetBase() noexcept;

        /// See GetBase.
        BJIT_API static std::uintptr_t Base;
    };

    /// @return Where guest address 0 is in the process: 0 with identity addressing, the
    ///         arena's start with based addressing.
    inline std::uintptr_t GetBase() noexcept
    {
        return Space::Base;
    }

    /// Finds guest memory in the process.
    ///
    /// @tparam T The type the memory is read as.
    /// @param address The guest address.
    /// @return The process's pointer to it.
    template <typename T>
    T* ToPointer(Address address) noexcept
    {
        return reinterpret_cast<T*>(GetBase() + address);
    }

    /// Finds the guest address of a pointer into guest memory.
    ///
    /// @param pointer A pointer into guest memory; any other gives a meaningless address.
    /// @return Its guest address.
    inline Address ToAddress(const void* pointer) noexcept
    {
        return static_cast<Address>(reinterpret_cast<std::uintptr_t>(pointer) - GetBase());
    }

    /// A range of guest memory.
    struct AddressRange
    {
        Address Start = 0;      ///< Where it starts.
        std::uint32_t Size = 0; ///< How many bytes it has.

        /// Compares two ranges field by field.
        friend bool operator==(const AddressRange&, const AddressRange&) = default;
    };

    /// Which pages of guest memory were written: a byte for each 4 KB page of the 4 GB,
    /// nonzero once the page is written.
    ///
    /// Translated code marks stores to trackable pages. Host code marks those it
    /// writes through Store, and reports others through Note. WriteWatch takes the marks
    /// when asked which pages were written; see Machine::TrackWrites.
    ///
    /// @see WriteWatch, which reads and clears the marks; translate::WritePlan, which decides
    ///      which stores of translated code mark, and how; translate::amd64::marks, the
    ///      registers the emitted marking code uses.
    class WriteMarks
    {
    public:
        /// How far an address shifts right to give its page.
        static constexpr std::uint32_t PageShift = 12;
        /// How many pages the 4 GB have: a mark for each.
        static constexpr std::size_t MapSize = std::size_t{ 1 } << (32 - PageShift);
        /// Address bits below one coarse write-watch region.
        static constexpr unsigned RegionShift = 29;
        /// One byte per 512 MiB, stored immediately before the page marks.
        static constexpr unsigned RegionCount = 1u << (32 - RegionShift);
        /// A written page's mark.
        static constexpr std::uint8_t Written = 1;

        /// Reports that host code wrote a range other than through Store: copied into guest
        /// memory, or had the host's kernel read a file into it. Thread-safe.
        ///
        /// @param address Where the write started.
        /// @param size How many bytes it wrote; called after it.
        static void Note(Address address, std::uint32_t size) noexcept
        {
            if (size == 0)
            {
                return;
            }
            const std::uint64_t first = address >> PageShift;
            const std::uint64_t last = std::min<std::uint64_t>((std::uint64_t(address) + size - 1) >> PageShift, MapSize - 1);
            for (std::uint64_t page = first; page <= last; page++)
            {
                std::atomic_ref(Marks.Pages[page]).store(Written, std::memory_order_release);
            }
        }

    private:
        friend class WriteWatch;
        friend class bjit::execute::StubTable;

        /// The marks, placed so that the map's address is PageShift modulo 32: translated
        /// code holds it in a register that SHRX also takes its count from. See
        /// WriteMarks.hpp in translate/amd64.
        struct Map
        {
            std::uint8_t Lead[PageShift - RegionCount]; ///< Padding that places Pages.
            std::uint8_t Regions[RegionCount];          ///< Reverse order for negative indexing from Pages.
            std::uint8_t Pages[MapSize];                ///< A mark for each page.
        };

        static_assert(offsetof(Map, Pages) == PageShift);
        static_assert(offsetof(Map, Regions) + RegionCount == offsetof(Map, Pages));

        /// The marks, for the whole process.
        alignas(64) BJIT_API static Map Marks;
    };

    /// Reads a value from guest memory, which need not be aligned for its type.
    ///
    /// @tparam T The value's type.
    /// @param address Where it is.
    /// @return The value.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    T Load(Address address) noexcept
    {
        T value;
        std::memcpy(&value, ToPointer<const void>(address), sizeof(T));
        return value;
    }

    /// Writes a value to guest memory, which need not be aligned for its type, and marks
    /// its pages written.
    ///
    /// @tparam T The value's type.
    /// @param address Where to write it.
    /// @param value The value.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void Store(Address address, const T& value) noexcept
    {
        std::memcpy(ToPointer<void>(address), &value, sizeof(T));
        WriteMarks::Note(address, sizeof(T));
    }

    /// A pointer field in a guest structure: 32 bits, unlike a host pointer.
    ///
    /// @tparam T The type it points to.
    template <typename T>
    struct Pointer32
    {
        Address Value; ///< The guest address it holds.

        /// @return The process's pointer to what it points to.
        T* Get() const noexcept
        {
            return ToPointer<T>(Value);
        }

        /// @return The process's pointer to what it points to, for member access.
        T* operator->() const noexcept
        {
            return Get();
        }

        /// @return Whether it holds an address other than 0.
        explicit operator bool() const noexcept
        {
            return Value != 0;
        }
    };

    static_assert(sizeof(Pointer32<int>) == 4);
}
