#include "bil/StateLayout.hpp"

#include <format>
#include <utility>

namespace bjit::bil
{
    std::uint32_t StateLayout::add(std::string name, Type type, SlotHome home)
    {
        m_Slots.push_back({ std::move(name), type, home });
        return size() - 1;
    }

    std::uint32_t StateLayout::addArray(std::string name, Type type, std::uint32_t length, std::uint32_t offset, std::uint32_t stride)
    {
        const std::uint32_t first = size();
        for (std::uint32_t i = 0; i < length; i++)
        {
            m_Slots.push_back({ std::format("{}{}", name, i), type, { offset + i * stride, 0 } });
        }
        m_Arrays.push_back({ .Name = std::move(name), .First = first, .Length = length, .Stride = stride });
        return first;
    }

    void StateLayout::makeStack(std::uint32_t first, std::uint32_t top, std::uint32_t held, std::uint32_t cached)
    {
        for (SlotArray& array : m_Arrays)
        {
            if (array.First == first)
            {
                array.Top = top;
                array.Held = held;
                array.Cached = cached;
            }
        }
    }

    const SlotArray* StateLayout::arrayAt(std::uint32_t first) const noexcept
    {
        for (const SlotArray& array : m_Arrays)
        {
            if (array.First == first)
            {
                return &array;
            }
        }
        return nullptr;
    }

    const SlotArray* StateLayout::arrayOf(std::uint32_t slot) const noexcept
    {
        for (const SlotArray& array : m_Arrays)
        {
            if (slot >= array.First && slot - array.First < array.Length)
            {
                return &array;
            }
        }
        return nullptr;
    }
}
