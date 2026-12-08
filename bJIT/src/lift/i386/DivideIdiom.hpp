#pragma once

#include "bil/Block.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <optional>

// The shape Lifter::divide writes for a 32-bit DIV or IDIV by a register, recognized whole:
// a lowering that has the host's own division runs it in place of the lifted ops. Their #DE
// fault is the host's.
namespace bjit::lift
{
    struct DivideMatch
    {
        bool Signed = false;
        // The title register slot of the divisor.
        std::uint32_t Divisor = 0;
    };

    // Whether block, lifted from one title instruction that goes on at next, is DIV or IDIV
    // of EDX:EAX by a 32-bit register, as Lifter::divide lifts it.
    std::optional<DivideMatch> matchDivide(const bil::Block& block, Address next);
}
