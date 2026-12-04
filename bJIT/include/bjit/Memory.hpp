#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>

#include <cstdint>
#include <cstring>
#include <type_traits>

namespace bjit
{
    // A title address.
    using Address = std::uint32_t;

    // Where title memory lives in the process. Identity: at the title's own addresses,
    // below 4 GB, so that title addresses are process addresses. Based: in 4 GB reserved
    // anywhere, aligned to 4 GB, so that a title address is the low 32 bits of the process
    // address; for hosts whose low 4 GB are not free, such as Wine, which maps its own
    // structures where titles load. Automatic: identity where the title's image can be
    // placed at its address, based otherwise, decided when the image is loaded.
    enum class TitleAddressing
    {
        Automatic,
        Identity,
        Based
    };

    // Chooses how title memory is placed, for the whole process. Fails with AlreadyLoaded
    // once title memory is reserved.
    BJIT_API Result<void> setTitleAddressing(TitleAddressing addressing);

    // The placement in use: Automatic until it is decided.
    BJIT_API TitleAddressing titleAddressing() noexcept;

    // Where title address 0 is in the process: 0 with identity addressing.
    class TitleSpace
    {
    public:
        static std::uintptr_t base() noexcept
        {
            return s_Base;
        }

    private:
        friend class TitleArena;
        BJIT_API static std::uintptr_t s_Base;
    };

    template <typename T>
    T* toPointer(Address address) noexcept
    {
        return reinterpret_cast<T*>(TitleSpace::base() + address);
    }

    // Only valid for title memory.
    inline Address toAddress(const void* pointer) noexcept
    {
        return static_cast<Address>(reinterpret_cast<std::uintptr_t>(pointer) - TitleSpace::base());
    }

    // A range of title memory.
    struct AddressRange
    {
        Address Start = 0;
        std::uint32_t Size = 0;

        friend bool operator==(const AddressRange&, const AddressRange&) = default;
    };

    // Title data is not necessarily aligned for the host type.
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
    }

    // A pointer field in a title layout: always 32 bits, unlike a native pointer.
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
