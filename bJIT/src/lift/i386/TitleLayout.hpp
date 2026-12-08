#pragma once

#include "bil/StateLayout.hpp"

#include <cstdint>

// The title's i386 state as bIL slots, at their homes in ThreadContext: what the i386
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
        // The arithmetic flags and DF, as i1s at their bits of EFLAGS.
        constexpr std::uint32_t CF = 8;
        constexpr std::uint32_t PF = 9;
        constexpr std::uint32_t AF = 10;
        constexpr std::uint32_t ZF = 11;
        constexpr std::uint32_t SF = 12;
        constexpr std::uint32_t DF = 13;
        constexpr std::uint32_t OF = 14;
        // The thread's FS base, where FS-relative operands are.
        constexpr std::uint32_t KPCR = 15;
        // A ServiceRequest for the dispatcher, as a block leaves.
        constexpr std::uint32_t Service = 16;
        // x87: the stack's top, which ST(i) is FPR (FPUTop + i) modulo 8 from; the status
        // word's condition bits, as i1s at their bits of it; and the control word.
        constexpr std::uint32_t FPUTop = 17;
        constexpr std::uint32_t C0 = 18;
        constexpr std::uint32_t C1 = 19;
        constexpr std::uint32_t C2 = 20;
        constexpr std::uint32_t C3 = 21;
        constexpr std::uint32_t FPUControl = 22;
        constexpr std::uint32_t MXCSR = 23;
        // Arrays of eight: the x87 registers as f64s, XMM0 to XMM7, and MM0 to MM7, which
        // are kept apart from the x87 registers.
        constexpr std::uint32_t FPR = 24;
        constexpr std::uint32_t XMM = 32;
        constexpr std::uint32_t MM = 40;
        // Which x87 registers hold a value: bit i, physical register i, FPR + i.
        constexpr std::uint32_t FPUTags = 48;
    }

    // The layout, built once.
    const bil::StateLayout& titleLayout();
}
