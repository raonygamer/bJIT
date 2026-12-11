#pragma once

#include "bil/Block.hpp"

#include <cstdint>

namespace bjit::lower
{
    // A division that a host's division of a dividend twice its divisor's width makes, as
    // the guest's DIV and IDIV are lifted: of the dividend or(shl(zext(High), w),
    // zext(Low)) and the divisor Divisor extended as the division is signed, each of w
    // bits, 16 or 32; with a fault after it, Check, of FaultKind::Arithmetic where the
    // quotient extended from its low w bits is not the quotient, and between the two
    // nothing that has an effect but the remainder of the same operands. Then the
    // division, and the remainder, fault where the host's does: at a zero divisor, or a
    // quotient past w bits.
    struct NarrowDivision
    {
        bool Found = false;
        bool Signed = false;
        // The value's width in bits: the divisor's, the quotient's and the remainder's.
        std::uint32_t Width = 0;
        std::uint32_t High = 0;
        std::uint32_t Low = 0;
        std::uint32_t Divisor = 0;
        // The quotient's operation and the remainder's, NoNarrow where the block has none.
        std::uint32_t Quotient = 0;
        std::uint32_t Remainder = 0;
        std::uint32_t Check = 0;
    };

    inline constexpr std::uint32_t NoNarrow = UINT32_MAX;

    // The narrow division operation index computes, its quotient or its remainder, if it
    // is one.
    NarrowDivision narrowDivisionOf(const bil::Block& code, std::uint32_t index);
}
