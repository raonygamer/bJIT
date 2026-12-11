#pragma once

#include "bil/StateLayout.hpp"

#include <cstdint>

// The guest's i386 state as bIL slots, at their homes in ThreadContext: what the i386
// lifter reads and writes, and the only place bIL's slots get i386 names.
namespace bjit::lift
{
    // The slots' numbers. The general registers are numbered in i386 encoding order, so that
    // a register's number is its slot's.
    namespace slots
    {
        constexpr std::uint32_t EAX = 0;
        constexpr std::uint32_t ECX = 1;
        constexpr std::uint32_t EDX = 2;
        constexpr std::uint32_t EBX = 3;
        constexpr std::uint32_t ESP = 4;
        constexpr std::uint32_t EBP = 5;
        constexpr std::uint32_t ESI = 6;
        constexpr std::uint32_t EDI = 7;
        // The status flags, one flags value at EFLAGS (bil/Flags.hpp), and DF, an i1 at
        // its bit.
        constexpr std::uint32_t Status = 8;
        constexpr std::uint32_t DF = 9;
        // The thread's FS base, where FS-relative operands are.
        constexpr std::uint32_t KPCR = 10;
        // A ServiceRequest for the dispatcher, as a block leaves.
        constexpr std::uint32_t Service = 11;
        // x87: the stack's top, which ST(i) is FPR (FPUTop + i) modulo 8 from; the status
        // word's condition bits, as i1s at their bits of it; and the control word.
        constexpr std::uint32_t FPUTop = 12;
        constexpr std::uint32_t C0 = 13;
        constexpr std::uint32_t C1 = 14;
        constexpr std::uint32_t C2 = 15;
        constexpr std::uint32_t C3 = 16;
        constexpr std::uint32_t FPUControl = 17;
        constexpr std::uint32_t MXCSR = 18;
        // Arrays of eight: the x87 registers as f64s, XMM0 to XMM7, and MM0 to MM7, which
        // are kept apart from the x87 registers.
        constexpr std::uint32_t FPR = 19;
        constexpr std::uint32_t XMM = 27;
        constexpr std::uint32_t MM = 35;
        // Which x87 registers hold a value: bit i, physical register i, FPR + i.
        constexpr std::uint32_t FPUTags = 43;
        // ST(0), the x87 stack's cached top: FPR's register at FPUTop is stale.
        constexpr std::uint32_t ST0 = 44;
    }

    // The layout, built once.
    const bil::StateLayout& guestLayout();
}
