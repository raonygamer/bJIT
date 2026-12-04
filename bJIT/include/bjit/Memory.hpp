#pragma once

#include <cstdint>
#include <cstring>
#include <type_traits>

namespace bjit
{
    // A title address. Title memory lives at the same address in the process, below 4 GB.
    using Address = std::uint32_t;

    template <typename T>
    T* toPointer(Address address) noexcept
    {
        return reinterpret_cast<T*>(static_cast<std::uintptr_t>(address));
    }

    // Only valid for memory below 4 GB, which is where all title memory lives.
    inline Address toAddress(const void* pointer) noexcept
    {
        return static_cast<Address>(reinterpret_cast<std::uintptr_t>(pointer));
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
