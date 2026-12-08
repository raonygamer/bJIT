#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace bjit::bil
{
    // The types of bIL's values. There is no 80-bit float: x87 values are f64, and the
    // title's 80-bit formats are converted by host helpers.
    enum class Type : std::uint8_t
    {
        I1,
        I8,
        I16,
        I32,
        I64,
        F32,
        F64,
        V128
    };

    constexpr std::size_t TypeCount = 8;

    // A set of types, a bit for each.
    using TypeMask = std::uint8_t;

    constexpr TypeMask maskOf(Type type) noexcept
    {
        return static_cast<TypeMask>(1u << static_cast<unsigned>(type));
    }

    constexpr TypeMask IntegerTypeMask = maskOf(Type::I8) | maskOf(Type::I16) | maskOf(Type::I32) | maskOf(Type::I64);
    // The integers and i1: what the bitwise operations and selects take.
    constexpr TypeMask BitTypeMask = IntegerTypeMask | maskOf(Type::I1);
    constexpr TypeMask FloatTypeMask = maskOf(Type::F32) | maskOf(Type::F64);
    // What memory holds: all but i1.
    constexpr TypeMask MemoryTypeMask = IntegerTypeMask | FloatTypeMask | maskOf(Type::V128);

    constexpr bool isIn(Type type, TypeMask mask) noexcept
    {
        return (maskOf(type) & mask) != 0;
    }

    constexpr unsigned bitWidth(Type type) noexcept
    {
        constexpr unsigned WidthTable[TypeCount] = { 1, 8, 16, 32, 64, 32, 64, 128 };
        return WidthTable[static_cast<std::size_t>(type)];
    }

    // bIL's name for the type: i1, i8, i16, i32, i64, f32, f64, v128.
    constexpr std::string_view typeName(Type type) noexcept
    {
        constexpr std::string_view NameTable[TypeCount] = { "i1", "i8", "i16", "i32", "i64", "f32", "f64", "v128" };
        return NameTable[static_cast<std::size_t>(type)];
    }
}
