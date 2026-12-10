#pragma once

#include "bil/Type.hpp"

#include <array>
#include <cstdint>
#include <string_view>

// The flags value and the definitions of the operations that compute it. A flags value
// holds CF, PF, AF, ZF, SF and OF at their EFLAGS bits, and no others.
//
// A flagsof operation computes the flags one operation of a kind leaves, over the same
// operands as the operation that computes its result. Each kind's definition says, for
// each flag, whether it is computed by the formula below, preserved from the flags
// operand the kind then takes, or unspecified. The annotations a printer shows derive
// from this table; nothing else states them.
namespace bjit::bil
{
    enum class Flag : std::uint8_t
    {
        CF = 0,
        PF = 2,
        AF = 4,
        ZF = 6,
        SF = 7,
        OF = 11
    };

    constexpr std::uint32_t bitOf(Flag flag) noexcept
    {
        return 1u << static_cast<unsigned>(flag);
    }

    // The bits a flags value has.
    constexpr std::uint32_t StatusMask = bitOf(Flag::CF) | bitOf(Flag::PF) | bitOf(Flag::AF) | bitOf(Flag::ZF) | bitOf(Flag::SF) | bitOf(Flag::OF);
    constexpr std::array<Flag, 6> FlagOrder = { Flag::CF, Flag::PF, Flag::AF, Flag::ZF, Flag::SF, Flag::OF };

    // N below is the operation's width in bits, r its result. "The result flags": ZF where r
    // is zero, SF bit N-1 of r, PF where bits 0 to 7 of r have an even number of ones.
    enum class FlagsKind : std::uint8_t
    {
        // a + b. CF the carry out of bit N-1, OF the signed overflow, AF the carry out of
        // bit 3; the result flags.
        Add,
        // a - b. CF the borrow into bit N-1, OF the signed overflow, AF the borrow from bit
        // 4; the result flags. CMP is this, its result unused.
        Sub,
        // a + b + CF of the flags operand, as Add.
        AddWithCarry,
        // a - b - CF of the flags operand, as Sub.
        SubWithBorrow,
        // a + 1, as Add; CF preserved.
        Increment,
        // a - 1, as Sub; CF preserved.
        Decrement,
        // 0 - a, as Sub: CF set where a is not zero.
        Negate,
        // Of r, the result of AND, OR, XOR or TEST: CF and OF clear, AF unspecified; the
        // result flags.
        Logic,
        // a shifted by count b, which is masked to 5 bits. A masked count of 0 preserves
        // every flag. Otherwise CF the last bit shifted out, unspecified where the count
        // is not less than N; OF, where the count is 1, for left shifts CF xor bit N-1 of
        // r, for SHR bit N-1 of a, for SAR clear, unspecified for other counts; AF
        // unspecified; the result flags.
        ShiftLeft,
        ShiftRight,
        ShiftRightArithmetic,
        // a rotated by count b, masked to 5 bits. A masked count of 0 preserves every flag.
        // Otherwise CF, ROL: bit 0 of r, ROR: bit N-1 of r; OF, where the count is 1, ROL:
        // CF xor bit N-1 of r, ROR: the xor of r's two top bits, unspecified for other
        // counts; PF, AF, ZF and SF preserved.
        RotateLeft,
        RotateRight,
        // a * b, of unsigned and signed operands: CF and OF set where the product does
        // not fit N bits (unsigned), or N bits as a signed value; SF, ZF, AF and PF
        // unspecified.
        MultiplyUnsigned,
        MultiplySigned,
        // BSF and BSR of a: ZF where a is zero; the others unspecified.
        BitScan,
        // BT of a at bit b, b modulo N: CF that bit; ZF preserved; OF, SF, AF and PF
        // unspecified.
        BitTest,
        // COMISS and UCOMISS of floats a and b, f32 or f64: ZF, PF and CF 111 unordered,
        // 100 equal, 001 a less, 000 a greater; OF, SF and AF clear.
        FloatCompare,
        Count
    };

    constexpr std::size_t FlagsKindCount = static_cast<std::size_t>(FlagsKind::Count);

    enum class FlagOutcome : std::uint8_t
    {
        Computed,
        Preserved,
        Unspecified
    };

    struct FlagsDefinition
    {
        FlagsKind Kind;
        std::string_view Name;
        // Its operands before the flags operand: a, or a and b.
        std::uint8_t DataOperands;
        // Whether it takes the flags before it, as its last operand: those it preserves,
        // or adds or subtracts CF of.
        bool TakesFlags;
        // Where a masked count of zero preserves every flag.
        bool CountZeroPreserves;
        // For each flag, in FlagOrder, where the operation runs, a count not zero.
        std::array<FlagOutcome, 6> Outcomes;
    };

    namespace definition
    {
        constexpr FlagOutcome C = FlagOutcome::Computed;
        constexpr FlagOutcome P = FlagOutcome::Preserved;
        constexpr FlagOutcome U = FlagOutcome::Unspecified;
    }

    //                                                          CF PF AF ZF SF OF
    inline constexpr std::array<FlagsDefinition, FlagsKindCount> FlagsTable = { {
        { FlagsKind::Add, "add", 2, false, false, { definition::C, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::Sub, "sub", 2, false, false, { definition::C, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::AddWithCarry, "adc", 2, true, false, { definition::C, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::SubWithBorrow, "sbb", 2, true, false, { definition::C, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::Increment, "inc", 1, true, false, { definition::P, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::Decrement, "dec", 1, true, false, { definition::P, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::Negate, "neg", 1, false, false, { definition::C, definition::C, definition::C, definition::C, definition::C, definition::C } },
        { FlagsKind::Logic, "logic", 1, false, false, { definition::C, definition::C, definition::U, definition::C, definition::C, definition::C } },
        { FlagsKind::ShiftLeft, "shl", 2, true, true, { definition::C, definition::C, definition::U, definition::C, definition::C, definition::C } },
        { FlagsKind::ShiftRight, "shr", 2, true, true, { definition::C, definition::C, definition::U, definition::C, definition::C, definition::C } },
        { FlagsKind::ShiftRightArithmetic, "sar", 2, true, true, { definition::C, definition::C, definition::U, definition::C, definition::C, definition::C } },
        { FlagsKind::RotateLeft, "rol", 2, true, true, { definition::C, definition::P, definition::P, definition::P, definition::P, definition::C } },
        { FlagsKind::RotateRight, "ror", 2, true, true, { definition::C, definition::P, definition::P, definition::P, definition::P, definition::C } },
        { FlagsKind::MultiplyUnsigned, "mulu", 2, false, false, { definition::C, definition::U, definition::U, definition::U, definition::U, definition::C } },
        { FlagsKind::MultiplySigned, "muls", 2, false, false, { definition::C, definition::U, definition::U, definition::U, definition::U, definition::C } },
        { FlagsKind::BitScan, "bitscan", 1, false, false, { definition::U, definition::U, definition::U, definition::C, definition::U, definition::U } },
        { FlagsKind::BitTest, "bt", 2, true, false, { definition::C, definition::U, definition::U, definition::P, definition::U, definition::U } },
        { FlagsKind::FloatCompare, "fcmp", 2, false, false, { definition::C, definition::C, definition::C, definition::C, definition::C, definition::C } },
    } };

    constexpr const FlagsDefinition& definitionOf(FlagsKind kind) noexcept
    {
        return FlagsTable[static_cast<std::size_t>(kind)];
    }

    // A flagsof's Auxiliary: its kind, and the type of its data operands.
    constexpr std::uint32_t flagsAuxiliary(FlagsKind kind, Type width) noexcept
    {
        return static_cast<std::uint32_t>(kind) | (static_cast<std::uint32_t>(width) << 8);
    }

    constexpr FlagsKind kindOf(std::uint32_t auxiliary) noexcept
    {
        return static_cast<FlagsKind>(auxiliary & 0xFF);
    }

    constexpr Type widthOf(std::uint32_t auxiliary) noexcept
    {
        return static_cast<Type>((auxiliary >> 8) & 0xFF);
    }

    // A flags value, and its bits that no definition gave a value: those an operation left
    // unspecified, and those taken or computed from such bits.
    struct FlagsValue
    {
        std::uint32_t Flags = 0;
        std::uint32_t Undefined = 0;
    };

    // What the flags a definition leaves unspecified are: as the host's instruction leaves
    // them where it is an amd64, clear elsewhere; or clear on every host, as expansions
    // leave them (docs/semantics.md section 7). For the whole process, Host as it starts.
    enum class UnspecifiedFlags : std::uint8_t
    {
        Host,
        Clear
    };

    void setUnspecifiedFlags(UnspecifiedFlags unspecified) noexcept;

    // The flags an operation of kind leaves, of N-bit operands a and b, after previous:
    // computed by the definitions, unspecified flags as setUnspecifiedFlags chose.
    FlagsValue flagsOf(FlagsKind kind, Type width, std::uint64_t a, std::uint64_t b, FlagsValue previous) noexcept;
    std::uint32_t flagsOf(FlagsKind kind, Type width, std::uint64_t a, std::uint64_t b, std::uint32_t previous) noexcept;

    // The i386's conditions, by the number Jcc, SETcc and CMOVcc encode: O, NO, B, AE, E,
    // NE, BE, A, S, NS, P, NP, L, GE, LE, G.
    constexpr bool conditionHolds(std::uint32_t condition, std::uint32_t flags) noexcept
    {
        const bool cf = (flags & bitOf(Flag::CF)) != 0;
        const bool pf = (flags & bitOf(Flag::PF)) != 0;
        const bool zf = (flags & bitOf(Flag::ZF)) != 0;
        const bool sf = (flags & bitOf(Flag::SF)) != 0;
        const bool of = (flags & bitOf(Flag::OF)) != 0;
        bool holds = false;
        switch (condition >> 1)
        {
        case 0:
            holds = of;
            break;
        case 1:
            holds = cf;
            break;
        case 2:
            holds = zf;
            break;
        case 3:
            holds = cf || zf;
            break;
        case 4:
            holds = sf;
            break;
        case 5:
            holds = pf;
            break;
        case 6:
            holds = sf != of;
            break;
        default:
            holds = zf || sf != of;
            break;
        }
        return (condition & 1) != 0 ? !holds : holds;
    }

    // The flags condition reads.
    constexpr std::uint32_t conditionFlags(std::uint32_t condition) noexcept
    {
        constexpr std::uint32_t ReadTable[] = {
            bitOf(Flag::OF),
            bitOf(Flag::CF),
            bitOf(Flag::ZF),
            bitOf(Flag::CF) | bitOf(Flag::ZF),
            bitOf(Flag::SF),
            bitOf(Flag::PF),
            bitOf(Flag::SF) | bitOf(Flag::OF),
            bitOf(Flag::ZF) | bitOf(Flag::SF) | bitOf(Flag::OF),
        };
        return ReadTable[(condition >> 1) & 7];
    }

    constexpr std::string_view conditionName(std::uint32_t condition) noexcept
    {
        constexpr std::string_view NameTable[] = { "o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g" };
        return NameTable[condition & 15];
    }
}
