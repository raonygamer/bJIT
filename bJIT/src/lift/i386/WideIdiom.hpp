#pragma once

#include "bil/Block.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <optional>

// The shapes Lifter::widen and Lifter::divide write at 32 bits, by a register or memory,
// recognized whole: MUL and IMUL of EAX into EDX:EAX, and DIV and IDIV of EDX:EAX. A lowering
// that has the host's own runs it in place of the lifted operations; a division's #DE fault is the
// host's.
namespace bjit::lift
{
    enum class WideOperation : std::uint8_t
    {
        Multiply,
        Divide
    };

    struct WideMatch
    {
        WideOperation Operation = WideOperation::Multiply;
        bool Signed = false;
        // The guest register slot of the multiplier or divisor, or the value of the address
        // it is loaded from, and ~0 for the other.
        std::uint32_t Source = ~std::uint32_t{ 0 };
        std::uint32_t Address = ~std::uint32_t{ 0 };
    };

    // Whether block, lifted from one guest instruction that goes on at next, is MUL, IMUL,
    // DIV or IDIV with a 32-bit register or memory operand, as Lifter::widen and
    // Lifter::divide lift them.
    std::optional<WideMatch> matchWide(const bil::Block& block, Address next);
}
