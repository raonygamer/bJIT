#pragma once

#include "bil/Type.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace bjit::bil
{
    // Where a slot's value is kept between blocks: at Offset in the state the block runs
    // against. An i1 slot is bit Bit of the byte there.
    struct SlotHome
    {
        std::uint32_t Offset = 0;
        std::uint8_t Bit = 0;
    };

    struct Slot
    {
        // The name a lifter gives it, which bIL only prints: EBX, ZF.
        std::string Name;
        Type DataType;
        SlotHome Home;
    };

    // Slots that getstateat and setstateat index: Length of them, from First, whose homes
    // are Stride bytes apart.
    struct SlotArray
    {
        std::string Name;
        std::uint32_t First;
        std::uint32_t Length;
        std::uint32_t Stride;
    };

    // The title state a lifter declares: numbered slots, each a type and a home. bIL knows
    // slots only by their numbers; the names are for logs.
    class StateLayout
    {
    public:
        // Adds a slot, and returns its number.
        std::uint32_t add(std::string name, Type type, SlotHome home);
        // Adds length slots of type, named name0, name1…, at offset and every stride bytes
        // after, and returns the first one's number. Not of i1.
        std::uint32_t addArray(std::string name, Type type, std::uint32_t length, std::uint32_t offset, std::uint32_t stride);

        std::uint32_t size() const noexcept
        {
            return static_cast<std::uint32_t>(m_Slots.size());
        }

        const Slot& slot(std::uint32_t number) const noexcept
        {
            return m_Slots[number];
        }

        // The array whose first slot is first.
        const SlotArray* arrayAt(std::uint32_t first) const noexcept;
        // The array slot is one of, if any.
        const SlotArray* arrayOf(std::uint32_t slot) const noexcept;

    private:
        std::vector<Slot> m_Slots;
        std::vector<SlotArray> m_Arrays;
    };
}
