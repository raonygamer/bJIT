#pragma once

#include "bil/Type.hpp"

#include <cstdint>
#include <optional>
#include <span>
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

    // No slot, where a slot's number may be absent.
    constexpr std::uint32_t NoSlot = 0xFFFFFFFF;

    // Slots that getstateat and setstateat index: Length of them, from First, whose homes
    // are Stride bytes apart.
    //
    // An array may be a stack, which the operations from its top reach: Top is then the
    // i32 slot that numbers the entry at the top, and Held the integer slot whose bit i
    // is set where entry i holds a value. A push moves the top down, modulo the length,
    // as an i386's x87 does.
    //
    // A stack may keep the entry at its top in a slot of its own, Cached, of the entries'
    // type: the array's slot that the top numbers is then stale, and the operations from
    // the top reach Cached for it. getstateat and setstateat reach the array's slots
    // only, whatever the top.
    struct SlotArray
    {
        std::string Name;
        std::uint32_t First;
        std::uint32_t Length;
        std::uint32_t Stride;
        std::uint32_t Top = NoSlot;
        std::uint32_t Held = NoSlot;
        std::uint32_t Cached = NoSlot;

        bool isStack() const noexcept
        {
            return Top != NoSlot;
        }
    };

    // The guest state a lifter declares: numbered slots, each a type and a home. bIL knows
    // slots only by their numbers; the names are for logs.
    class StateLayout
    {
    public:
        // Adds a slot, and returns its number.
        std::uint32_t add(std::string name, Type type, SlotHome home);
        // Adds length slots of type, named name0, name1…, at offset and every stride bytes
        // after, and returns the first one's number. Not of i1.
        std::uint32_t addArray(std::string name, Type type, std::uint32_t length, std::uint32_t offset, std::uint32_t stride);
        // Makes the array whose first slot is first a stack, of the slots top and held,
        // and cached where it keeps its top's entry in one. Its length is a power of two
        // that held has a bit for each of.
        void makeStack(std::uint32_t first, std::uint32_t top, std::uint32_t held, std::uint32_t cached = NoSlot);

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

        // Every array, in the order they were added.
        std::span<const SlotArray> arrays() const noexcept
        {
            return m_Arrays;
        }

    private:
        std::vector<Slot> m_Slots;
        std::vector<SlotArray> m_Arrays;
    };
}
