#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace bjit::bil
{
    // The types of bIL's values. f80 is the x87's extended float: a 64-bit significand with
    // its integer bit explicit and a 15-bit exponent, which a value holds as memory does,
    // its significand in the low 64 bits and its sign and exponent in the 16 above. Memory's
    // 80-bit format is no f80 value: fromextended and toextended convert an f64 from and to
    // its i64 and i16.
    //
    // flags is the status flags an arithmetic operation leaves, as one value: CF, PF, AF,
    // ZF, SF and OF, at the bits EFLAGS has them in (bil/Flags.hpp). Conditions and single
    // flags are read of it; nothing computes on it as an integer.
    enum class Type : std::uint8_t
    {
        I1,
        I8,
        I16,
        I32,
        I64,
        F32,
        F64,
        V128,
        F80,
        Flags
    };

    constexpr std::size_t TypeCount = 10;

    // A set of types, a bit for each.
    using TypeMask = std::uint16_t;

    constexpr TypeMask maskOf(Type type) noexcept
    {
        return static_cast<TypeMask>(1u << static_cast<unsigned>(type));
    }

    constexpr TypeMask AllTypeMask = static_cast<TypeMask>((1u << TypeCount) - 1);
    constexpr TypeMask IntegerTypeMask = maskOf(Type::I8) | maskOf(Type::I16) | maskOf(Type::I32) | maskOf(Type::I64);
    // The integers and i1: what the bitwise operations and selects take.
    constexpr TypeMask BitTypeMask = IntegerTypeMask | maskOf(Type::I1);
    constexpr TypeMask FloatTypeMask = maskOf(Type::F32) | maskOf(Type::F64) | maskOf(Type::F80);
    // What memory holds: all but i1 and f80.
    constexpr TypeMask MemoryTypeMask = IntegerTypeMask | maskOf(Type::F32) | maskOf(Type::F64) | maskOf(Type::V128);

    constexpr bool isIn(Type type, TypeMask mask) noexcept
    {
        return (maskOf(type) & mask) != 0;
    }

    constexpr unsigned bitWidth(Type type) noexcept
    {
        constexpr unsigned WidthTable[TypeCount] = { 1, 8, 16, 32, 64, 32, 64, 128, 80, 32 };
        return WidthTable[static_cast<std::size_t>(type)];
    }

    // The bits of a float type's significand, its integer bit counted; 0 for the others.
    constexpr unsigned significandWidth(Type type) noexcept
    {
        constexpr unsigned WidthTable[TypeCount] = { 0, 0, 0, 0, 0, 24, 53, 0, 64, 0 };
        return WidthTable[static_cast<std::size_t>(type)];
    }

    // bIL's name for the type: i1, i8, i16, i32, i64, f32, f64, v128, f80, flags.
    constexpr std::string_view typeName(Type type) noexcept
    {
        constexpr std::string_view NameTable[TypeCount] = { "i1", "i8", "i16", "i32", "i64", "f32", "f64", "v128", "f80", "flags" };
        return NameTable[static_cast<std::size_t>(type)];
    }
}
