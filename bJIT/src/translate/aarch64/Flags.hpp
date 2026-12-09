#pragma once

#include "translate/aarch64/Registers.hpp"

#include <asmjit/a64.h>

// Between the guest's flags as aarch64 translated code keeps them, NZCV and the parity register
// (aarch64/Registers.hpp), and the i386's EFLAGS, as the context and PUSHFD hold them; and
// between MXCSR and FPCR.
namespace bjit::aarch64regs
{
    inline const asmjit::Imm NZCV = asmjit::Imm(asmjit::a64::Predicate::SysReg::kNZCV);

    // out = EFLAGS: rest's bits, but for the kept flags, which come from NZCV and the parity
    // register; AF is clear. Uses first and second, and leaves NZCV as it is. out may be
    // rest, not first or second.
    inline void composeFlags(asmjit::a64::Assembler& a, const Gp& out, const Gp& rest, const Gp& first, const Gp& second)
    {
        using namespace asmjit::a64;
        a.mov(second, KeptFlags);
        a.bic(out, rest, second);
        a.mrs(first.x(), NZCV);
        a.ubfx(second, first, C, 1);
        a.orr(out, out, second);
        a.ubfx(second, first, Z, 1);
        a.orr(out, out, second, lsl(ZF));
        a.ubfx(second, first, N, 1);
        a.orr(out, out, second, lsl(SF));
        a.ubfx(second, first, V, 1);
        a.orr(out, out, second, lsl(OF));
        // PF where the parity register's low byte has an even number of ones.
        a.eor(second, Parity, Parity, lsr(4));
        a.eor(second, second, second, lsr(2));
        a.eor(second, second, second, lsr(1));
        a.and_(second, second, 1);
        a.eor(second, second, 1);
        a.orr(out, out, second, lsl(PF));
    }

    // NZCV and the parity register from the kept flags of eflags. Uses first and second.
    inline void decomposeFlags(asmjit::a64::Assembler& a, const Gp& eflags, const Gp& first, const Gp& second)
    {
        using namespace asmjit::a64;
        a.ubfx(first, eflags, CF, 1);
        a.lsl(second, first, C);
        a.ubfx(first, eflags, ZF, 1);
        a.orr(second, second, first, lsl(Z));
        a.ubfx(first, eflags, SF, 1);
        a.orr(second, second, first, lsl(N));
        a.ubfx(first, eflags, OF, 1);
        a.orr(second, second, first, lsl(V));
        a.msr(NZCV, second.x());
        // Zero has even parity, one odd.
        a.ubfx(first, eflags, PF, 1);
        a.eor(Parity, first, 1);
    }

    inline const asmjit::Imm FPCR = asmjit::Imm(asmjit::a64::Predicate::SysReg::kFPCR);

    // FPCR as MXCSR says: its rounding control, whose up and down are aarch64's the other way
    // round, and flush to zero where FTZ or DAZ are set, aarch64's FZ doing both. Uses first and
    // second; leaves NZCV as it is.
    inline void loadFPCR(asmjit::a64::Assembler& a, const Gp& mxcsr, const Gp& first, const Gp& second)
    {
        using namespace asmjit::a64;
        // RC is bits 13 and 14; RMode is bits 22 and 23, 1 up and 2 down.
        a.ubfx(first, mxcsr, 13, 1);
        a.lsl(first, first, 23);
        a.ubfx(second, mxcsr, 14, 1);
        a.orr(first, first, second, lsl(22));
        a.ubfx(second, mxcsr, 15, 1);
        a.orr(first, first, second, lsl(24));
        a.ubfx(second, mxcsr, 6, 1);
        a.orr(first, first, second, lsl(24));
        a.msr(FPCR, first.x());
    }
}
