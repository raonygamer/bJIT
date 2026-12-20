#pragma once

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"

#include <Zydis/Zydis.h>
#include <asmjit/a64.h>

/// The A64 register convention shared by the stubs and the translator.
namespace bjit::translate::aarch64
{
    using namespace asmjit::a64;

    constexpr Gp Context = x19;    ///< ThreadContext for this invocation.
    constexpr Gp Base = x20;       ///< Four-gigabyte aligned guest base, zero for identity.
    constexpr Gp Flags = w21;      ///< i386 EFLAGS except AF, ZF, SF and PF, independent of NZCV.
    constexpr Gp Pages = x22;      ///< Write mark map.
    constexpr Gp Written = w23;    ///< Page mark in W23 and the logical flag mask above it.
    constexpr Gp Indirect = x24;   ///< Base of the per-machine indirect branch table.
    constexpr Gp Status = w25;     ///< Guest-visible x87 comparison flags and TOP bits.
    constexpr Gp Control = w26;    ///< Guest precision and rounding control.
    constexpr Gp Auxiliary = w27;  ///< Bit 4 holds the auxiliary carry between observers.
    constexpr Gp FlagResult = w28; ///< W28 for CBZ, XOR of both halves for sign and byte parity.
    constexpr Gp Target = w17;     ///< Guest destination of a return or indirect transfer.
    constexpr Gp ESP = w4;         ///< Guest stack offset. SP always belongs to the host.

    /// TEST and logical operations clear these together. Keeping the mask above
    /// Written leaves its low word available as the constant one.
    constexpr unsigned LogicFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_AF | ZYDIS_CPUFLAG_OF;

    /// @param offset Byte offset in the current thread.
    /// @return A directly addressable field.
    inline Mem Field(std::size_t offset)
    {
        return ptr(Context, static_cast<std::int32_t>(offset));
    }

    /// Imports AF and independent ZF, SF and PF values, including combinations that cannot
    /// result from arithmetic. A clear PF is represented by an odd byte.
    /// @param a Destination assembler. W12 is scratch.
    inline void LoadResult(Assembler& a)
    {
        a.mov(Auxiliary, Flags);
        a.ubfx(w12, Flags, 2, 1);
        a.ubfx(FlagResult, Flags, 6, 1);
        // The low word will be !ZF. XOR with PF ^ ZF to recover !PF.
        a.eor(w12, w12, FlagResult);
        a.orr(w12, w12, Flags, lsl(24));
        a.eor(FlagResult, FlagResult, 1);
        a.orr(FlagResult.x(), FlagResult.x(), x12, lsl(32));
    }

    /// @param a Destination assembler. W12 is scratch.
    /// @param sign Include SF when packing the full set of flags.
    inline void PackParity(Assembler& a, bool sign = false)
    {
        a.eor(x12, FlagResult.x(), FlagResult.x(), ror(32));
        a.eor(x12, x12, x12, lsr(4));
        a.eor(x12, x12, x12, lsr(2));
        a.eon(x12, x12, x12, lsr(1));
        a.bfi(Flags, w12, 2, 1);
        if (sign)
        {
            // Only the final EON changed the top bit of the upper copy.
            a.eon(x12, xzr, x12, lsr(63));
            a.bfi(Flags, w12, 7, 1);
        }
    }

    /// Packs the arithmetic result flags only at an EFLAGS observer.
    /// @param a Destination assembler. W12 and NZCV are scratch.
    inline void PackResult(Assembler& a)
    {
        a.lsr(w12, Auxiliary, 4);
        a.bfi(Flags, w12, 4, 1);
        PackParity(a, true);
        a.cmp(FlagResult, 0);
        a.cset(w12, CondCode::kEQ);
        a.bfi(Flags, w12, 6, 1);
    }

    /// The table selects by the low half of Target. The entry verifies the high half.
    /// @param a Destination assembler. X16 is scratch.
    /// @param call Use the link register for a guest call.
    inline void LookUp(Assembler& a, bool call = false)
    {
        static_assert(BlockLinker::IndirectIndexBits == 16);
        a.add(x16, Indirect, Target, uxth(3));
        a.ldar(x16, ptr(x16));
        if (call)
            a.blr(x16);
        else
            a.br(x16);
    }

    /// MXCSR bits 13..15 are the two rounding bits and flush-to-zero.
    /// FPCR uses the same group at bit 22 with the rounding bits reversed.
    /// @param a Destination assembler. W15 and W16 are scratch.
    /// @param mxcsr Source register.
    inline void SetControl(Assembler& a, Gp mxcsr)
    {
        a.ubfx(w16, mxcsr, 13, 3);
        a.rbit(w15, mxcsr);
        a.bfxil(w16, w15, 17, 2);
        a.lsl(w16, w16, 22);
        a.msr(Predicate::SysReg::kFPCR, x16);
    }

    /// @param a Destination assembler. W15 and W16 are scratch.
    inline void LoadControl(Assembler& a)
    {
        a.ldr(w15, Field(offsetof(execute::ThreadContext, MXCSR)));
        SetControl(a, w15);
    }
}
