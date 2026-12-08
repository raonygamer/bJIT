#pragma once

#include "bil/Float80.hpp"
#include "bil/Interpreter.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

// What the interpreter's handlers share: reading and writing values, and the tables they
// are chosen from. Interpreter.cpp has the integer, state, memory and control handlers,
// FloatHandlers.cpp the float ones and VectorHandlers.cpp the v128 ones.
namespace bjit::bil::handlers
{
    constexpr std::size_t at(Type type) noexcept
    {
        return static_cast<std::size_t>(type);
    }

    constexpr std::size_t at(Opcode code) noexcept
    {
        return static_cast<std::size_t>(code);
    }

    constexpr std::size_t at(LaneFormat lanes) noexcept
    {
        return static_cast<std::size_t>(lanes);
    }

    // The low width bits.
    constexpr std::uint64_t lowBits(unsigned width) noexcept
    {
        return width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
    }

    template <typename U>
    U get(const Frame& frame, std::uint32_t value) noexcept
    {
        return static_cast<U>(frame.Values[value].Low);
    }

    template <typename U>
    void put(Frame& frame, std::uint32_t value, U result) noexcept
    {
        frame.Values[value] = { static_cast<std::uint64_t>(result), 0 };
    }

    // The unsigned integer of a float's bits.
    template <typename F>
    using FloatBitType = std::conditional_t<sizeof(F) == 4, std::uint32_t, std::uint64_t>;

    template <typename F>
    F getFloat(const Frame& frame, std::uint32_t value) noexcept
    {
        return std::bit_cast<F>(static_cast<FloatBitType<F>>(frame.Values[value].Low));
    }

    template <typename F>
    void putFloat(Frame& frame, std::uint32_t value, F result) noexcept
    {
        frame.Values[value] = { std::bit_cast<FloatBitType<F>>(result), 0 };
    }

    // An f80's value, and an f80 into one: its significand low, its sign and exponent in
    // the low 16 bits of High.
    inline Float80 getFloat80(const Frame& frame, std::uint32_t value) noexcept
    {
        const Cell& cell = frame.Values[value];
        return { cell.Low, static_cast<std::uint16_t>(cell.High) };
    }

    inline void putFloat80(Frame& frame, std::uint32_t value, Float80 result) noexcept
    {
        frame.Values[value] = { result.Significand, result.Top };
    }

    template <typename U>
    constexpr unsigned WidthOf = std::is_same_v<U, bool> ? 1 : sizeof(U) * 8;

    // Arithmetic on types narrower than int is done in unsigned, so that it wraps rather
    // than overflowing int.
    template <typename U>
    using Promoted = std::conditional_t<(sizeof(U) < sizeof(unsigned)), unsigned, U>;

    template <typename U>
    bool topBit(U value) noexcept
    {
        return ((value >> (WidthOf<U> - 1)) & 1) != 0;
    }

    // Ends the block, stopping at the instruction's source.
    inline const Instruction* stopAt(const Instruction* instruction, Frame& frame, StopReason reason, FaultKind fault) noexcept
    {
        *frame.Exit = { .Kind = ExitKind::Stop, .Reason = reason, .Fault = fault, .Source = instruction->Source };
        return nullptr;
    }

    // Copies the operand: zero extension, as values are already zero-extended, and bitcasts.
    inline const Instruction* copy(const Instruction* instruction, Frame& frame) noexcept
    {
        frame.Values[instruction->Result] = frame.Values[instruction->Operands[0]];
        return instruction + 1;
    }

    using TypeRow = std::array<Handler, TypeCount>;
    using HandlerTable = std::array<TypeRow, OpcodeCount>;
    using LaneRow = std::array<Handler, LaneFormatCount>;
    using LaneTable = std::array<LaneRow, OpcodeCount>;

    // Fills the float opcodes' rows of table.
    void addFloatUnit(HandlerTable& table);

    // The v128 opcodes' handlers, by their lanes.
    const LaneTable& vectorUnit();
}
