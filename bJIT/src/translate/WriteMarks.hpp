#pragma once

#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <cstdint>

namespace bjit
{
    // How translated code marks the pages its stores write in TitleWrites' map, without
    // branches or changing the title's flags: before the store, LEA computes the title
    // address of its first byte into Page and of its last into Last, and SHRX shifts both
    // into page numbers by Shift; after it, a store of Shift's low byte at Map + Page and
    // one at Map + Last mark exactly the pages written, the same one twice unless the store
    // crossed into the next. A byte store has no Last. Marking after the store means
    // whoever sees a mark also sees what was written.
    //
    // ExecutionStubs set Map and Shift where translated code is entered, and nothing else
    // changes them. Magnum's entry counters are reached from Map too, at the displacement
    // EntryCounts gives. Stores through ESP are not marked: the stack is not tracked.
    namespace marks
    {
        inline constexpr asmjit::x86::Gp Map = asmjit::x86::r10;
        inline constexpr asmjit::x86::Gp Shift = asmjit::x86::r9d;
        inline constexpr asmjit::x86::Gp Page = asmjit::x86::r11d;
        inline constexpr asmjit::x86::Gp Last = asmjit::x86::r8d;

        // SHRX counts with the low five bits, the page shift; the low byte is the mark.
        inline constexpr std::uint32_t ShiftValue = TitleWrites::PageShift;
        static_assert((ShiftValue & 31) == TitleWrites::PageShift && (ShiftValue & 0xFF) != 0);
    }
}
