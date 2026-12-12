#pragma once

#include <bjit/guest/Memory.hpp>

#include <asmjit/x86.h>

#include <cstdint>

namespace bjit
{
    // How translated code marks the pages its stores write in guest::WriteMarks' map, without
    // branches or changing the guest's flags: before the store, LEA computes the guest
    // address of its first byte into Page and of its last into Last, and SHRX shifts both
    // into page numbers by Count; after it, a store of guest::WriteMarks::Written at Map + Page
    // and one at Map + Last mark exactly the pages written, the same one twice unless the
    // store crossed into the next. A byte store has no Last. Marking after the store means
    // whoever sees a mark also sees what was written.
    //
    // Count is Map's low half: the map is placed so that its address is PageShift modulo
    // 32, the bits SHRX takes its count from, so that one register serves both. Hosts
    // without SHRX shift by the immediate.
    //
    // ExecutionStubTable set Map where translated code is entered, and nothing else changes
    // it. Magnum's entry counters are reached from Map too, at the displacement EntryCounterTable
    // gives. Stores through ESP are not marked: the stack is not tracked.
    namespace marks
    {
        inline constexpr asmjit::x86::Gp Map = asmjit::x86::r10;
        inline constexpr asmjit::x86::Gp Count = asmjit::x86::r10d;
        inline constexpr asmjit::x86::Gp Page = asmjit::x86::r11d;
        inline constexpr asmjit::x86::Gp Last = asmjit::x86::r8d;
    }
}
