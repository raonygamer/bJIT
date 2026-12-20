#pragma once

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"

#include <asmjit/a64.h>

/// The A64 register convention shared by the stubs and the translator.
namespace bjit::translate::aarch64
{
    using namespace asmjit::a64;

    constexpr Gp Context = x19;     ///< ThreadContext for this invocation.
    constexpr Gp Base = x20;        ///< Four-gigabyte aligned guest base, zero for identity.
    constexpr Gp Flags = w21;       ///< i386 EFLAGS except deferred parity, independent of NZCV.
    constexpr Gp Pages = x22;       ///< Write mark map.
    constexpr Gp Written = w23;     ///< Value with which to mark a page.
    constexpr Gp HostControl = x24; ///< FPCR on entry, preserved through nested calls.
    constexpr Gp Status = w25;      ///< Guest-visible x87 comparison flags and TOP bits.
    constexpr Gp Control = w26;     ///< Guest precision and rounding control.
    constexpr Gp HostStatus = x27;  ///< FPSR on entry.
    constexpr Gp Parity = w28;      ///< PF is set for even parity of this register's low byte.
    constexpr Gp Target = w17;      ///< Guest destination of a return or indirect transfer.
    constexpr Gp ESP = w4;          ///< Guest stack offset. SP always belongs to the host.

    /// @param offset Byte offset in the current thread.
    /// @return A directly addressable field.
    inline Mem Field(std::size_t offset)
    {
        return ptr(Context, static_cast<std::int32_t>(offset));
    }

    /// Restores deferred parity after loading a packed flags word.
    /// @param a Destination assembler.
    inline void LoadParity(Assembler& a)
    {
        a.ubfx(Parity, Flags, 2, 1);
        a.eor(Parity, Parity, 1);
    }

    /// Folds the low byte only for an observer of PF. Preserves NZCV.
    /// @param a Destination assembler. W12 is scratch.
    inline void PackParity(Assembler& a)
    {
        a.eor(w12, Parity, Parity, lsr(4));
        a.eor(w12, w12, w12, lsr(2));
        a.eon(w12, w12, w12, lsr(1));
        a.bfi(Flags, w12, 2, 1);
    }

    /// Looks up Target. The indirect prefix verifies all 32 bits.
    /// @param a Destination assembler. X16 is scratch.
    inline void LookUp(Assembler& a)
    {
        a.ldr(x16, Field(offsetof(execute::ThreadContext, IndirectTable)));
        a.ubfx(w15, Target, 0, BlockLinker::IndirectIndexBits);
        a.add(x16, x16, x15, lsl(3));
        a.ldar(x16, ptr(x16));
        a.br(x16);
    }

    /// Converts SSE rounding direction and flush-to-zero to FPCR.
    /// @param a Destination assembler. W15 and W16 are scratch.
    inline void LoadControl(Assembler& a)
    {
        a.ldr(w15, Field(offsetof(execute::ThreadContext, MXCSR)));
        a.ubfx(w16, w15, 14, 1);
        a.lsl(w16, w16, 22);
        a.lsr(w15, w15, 13);
        a.bfi(w16, w15, 23, 1);
        a.lsr(w15, w15, 2);
        a.bfi(w16, w15, 24, 1);
        a.msr(Predicate::SysReg::kFPCR, x16);
    }
}
