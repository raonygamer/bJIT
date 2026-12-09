#pragma once

#include <asmjit/a64.h>

#include <cstdint>

// Where aarch64 translated code keeps the guest's state, which aarch64/Translator.cpp and
// aarch64/ExecutionStubTable.cpp share.
//
// The guest's EAX to EDI, ESP among them, are in W19 to W26, in i386 encoding order, the
// host registers' upper halves zero. X27 holds the thread's ThreadContext and X28 the
// guest's base, zero with identity addressing, so that every guest access is
// [X28, Wn, UXTW] whichever the addressing. NZCV holds the guest's ZF, SF, OF and CF, CF
// as the C flag, and W12 a value whose low byte has the parity the guest's PF says. The
// direction flag stays in the context's EFLAGS, which string instructions read; AF is not
// kept. X14 is what stores mark the pages they write in (GuestWrites' map). W15 holds the
// guest address an indirect branch or a return goes to.
//
// XMM0 to XMM7 are in V16 to V23, MM0 to MM7 in V24 to V31's low halves; the x87 registers
// stay in the context (ThreadContext's DoubleFPR), as doubles. FPCR follows MXCSR's rounding and
// flush to zero. V0 to V7 are scratch, and V8 to V15 untouched.
//
// SP is the host's, and holds a return frame of 16 bytes for each guest call, its LR at the
// frame's start: see ExecutionStubTable. X0 to X11, X13, X16 and X17 are scratch; X18 is the
// platform's and never touched; X29 and X30 belong to the host's frame and return.
namespace bjit::aarch64regs
{
    using asmjit::a64::Gp;

    // The guest's general purpose register numbered index in i386 encoding order.
    inline Gp guest(std::uint32_t index) noexcept
    {
        return asmjit::a64::w(19 + index);
    }

    // XMMindex and MMindex.
    inline asmjit::a64::Vec xmm(std::uint32_t index) noexcept
    {
        return asmjit::a64::v(16 + index);
    }

    inline asmjit::a64::Vec mm(std::uint32_t index) noexcept
    {
        return asmjit::a64::v(24 + index);
    }

    inline constexpr std::uint32_t ESP = 4;

    inline const Gp Context = asmjit::a64::x27;
    inline const Gp Base = asmjit::a64::x28;
    inline const Gp Marks = asmjit::a64::x14;
    inline const Gp Parity = asmjit::a64::w12;
    inline const Gp Target = asmjit::a64::w15;

    // The bits of NZCV, and those of the i386's EFLAGS that translated code keeps.
    inline constexpr std::uint32_t N = 31;
    inline constexpr std::uint32_t Z = 30;
    inline constexpr std::uint32_t C = 29;
    inline constexpr std::uint32_t V = 28;
    inline constexpr std::uint32_t CF = 0;
    inline constexpr std::uint32_t PF = 2;
    inline constexpr std::uint32_t AF = 4;
    inline constexpr std::uint32_t ZF = 6;
    inline constexpr std::uint32_t SF = 7;
    inline constexpr std::uint32_t DF = 10;
    inline constexpr std::uint32_t OF = 11;
    inline constexpr std::uint32_t KeptFlags = (1u << CF) | (1u << PF) | (1u << AF) | (1u << ZF) | (1u << SF) | (1u << OF);
}
