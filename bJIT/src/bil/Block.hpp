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

    // A value: the result of the op at Index in its block, printed %Index. It is assigned
    // once, there, and never changes.
    struct Value
    {
        std::uint32_t Index;

        friend bool operator==(Value, Value) = default;
    };

    struct Op
    {
        Opcode Code;
        // The type the op computes: its result's, or for a store the stored value's.
        Type DataType = Type::I32;
        // Values, as indices of earlier ops; OpcodeInfo says how many.
        std::array<std::uint32_t, MaxOperandCount> Operands = {};
        // Constants and slot numbers, targets and stop reasons, as Opcode describes.
        std::uint64_t Immediate = 0;
        std::uint32_t Auxiliary = 0;
        // The title instruction it was lifted from.
        Address Source = 0;
    };

    // One block of title code in bIL: its ops in order, every value defined before it is
    // used, and a terminator last. Builder writes it, and Verifier checks it.
    struct Block
    {
        const StateLayout* Layout = nullptr;
        // The title address the block starts at.
        Address Start = 0;
        std::vector<Op> Ops;

        Type typeOf(Value value) const noexcept
        {
            return Ops[value.Index].DataType;
        }
    };
}
