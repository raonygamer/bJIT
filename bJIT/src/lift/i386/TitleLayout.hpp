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
    }

    // The layout, built once.
    const bil::StateLayout& titleLayout();
}
