#pragma once

#include <bjit/guest/Memory.hpp>

#include <asmjit/x86.h>

#include <cstdint>

namespace bjit::translate::amd64
{
    /// The host registers with which translated code marks the pages its stores write in
    /// guest::WriteMarks' map, without branches or changing the guest's flags.
    ///
    /// Before the store, LEA computes the guest address of its first byte into Page and of
    /// its last into Last, and SHRX shifts both into page numbers by Count; after it, a store
    /// of guest::WriteMarks::Written at Map + Page and one at Map + Last mark exactly the
    /// pages written, the same one twice unless the store crossed into the next. A byte store
    /// has no Last. Marking after the store means whoever sees a mark also sees what was
    /// written.
    ///
    /// Count is Map's low half: the map is placed so that its address is PageShift modulo 32,
    /// the bits SHRX takes its count from, so that one register serves both. Hosts without
    /// SHRX shift by the immediate.
    ///
    /// execute::StubTable sets Map where translated code is entered, and nothing else changes
    /// it. Magnum's entry counters are reached from Map too, at the displacement
    /// magnum::EntryCounterTable gives. Stores through ESP are not marked: the stack is not
    /// tracked.
    ///
    /// Write tracking is split over four places: guest::WriteMarks is the map, a byte per
    /// page; guest::WriteWatch reads and clears it; translate::WritePlan decides which stores
    /// mark, and how; these registers are what the emitted marking code uses.
    namespace marks
    {
        /// The address of the map's first mark, guest::WriteMarks::Marks.Pages.
        inline constexpr asmjit::x86::Gp Map = asmjit::x86::r10;
        /// Map's low half, whose low five bits, which SHRX takes as its count, are
        /// guest::WriteMarks::PageShift.
        inline constexpr asmjit::x86::Gp Count = asmjit::x86::r10d;
        /// The address, then the page, of a store's first byte.
        inline constexpr asmjit::x86::Gp Page = asmjit::x86::r11d;
        /// The address, then the page, of a store's last byte.
        inline constexpr asmjit::x86::Gp Last = asmjit::x86::r8d;
    }
}
