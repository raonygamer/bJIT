#pragma once

#include "bil/Opcode.hpp"
#include "bil/StateLayout.hpp"
#include "bil/Type.hpp"

#include <bjit/Memory.hpp>

#include <array>
#include <cstdint>
#include <vector>

namespace bjit::bil
{
    constexpr std::uint32_t MaxOperandCount = 3;

    // A value: the result of the operation at Index in its block, printed %Index. It is assigned
    // once, there, and never changes.
    struct Value
    {
        std::uint32_t Index;

        friend bool operator==(Value, Value) = default;
    };

    struct Operation
    {
        Opcode Code;
        // The type the operation computes: its result's, or for a store the stored value's.
        Type DataType = Type::I32;
        // Values, as indices of earlier operations; OpcodeInfo says how many.
        std::array<std::uint32_t, MaxOperandCount> Operands = {};
        // Constants and slot numbers, targets and stop reasons, as Opcode describes.
        std::uint64_t Immediate = 0;
        std::uint32_t Auxiliary = 0;
        // The guest instruction it was lifted from.
        Address Source = 0;
    };

    // Every slot, as a barrier's Immediate names them.
    constexpr std::uint64_t AllSlots = ~std::uint64_t{ 0 };

    // Whether barrier names slot.
    constexpr bool namesSlot(const Operation& barrier, std::uint32_t slot) noexcept
    {
        return slot >= 64 || ((barrier.Immediate >> slot) & 1) != 0;
    }

    // One block of guest code in bIL: its operations in order, every value defined before it is
    // used, and a terminator last. Builder writes it, and Verifier checks it.
    struct Block
    {
        const StateLayout* Layout = nullptr;
        // The guest address the block starts at.
        Address Start = 0;
        std::vector<Operation> Operations;

        Type typeOf(Value value) const noexcept
        {
            return Operations[value.Index].DataType;
        }
    };
}
