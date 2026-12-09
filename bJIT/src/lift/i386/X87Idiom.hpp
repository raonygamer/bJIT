#pragma once

#include "bil/Block.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <optional>

// The shapes Lifter::x87 writes, recognized whole: a lowering that has the host's own x87
// runs the instruction on it in place of the lifted operations, its stack and tags where the
// guest's are. What it does to the tags must be what the instruction does.
namespace bjit::lift
{
    enum class X87Operation : std::uint8_t
    {
        // Pushes Place.
        Load,
        // Place becomes ST(0), integers rounded as the control word says or, truncated,
        // toward zero.
        Store,
        StoreTruncated,
        // ST(Target) becomes ST(Target) operation Place, or reversed Place operation ST(Target).
        Add,
        Subtract,
        Multiply,
        Divide,
        // ST(0) becomes operation ST(0).
        Negate,
        Absolute,
        SquareRoot,
        Round,
        Sine,
        Cosine,
        // ST(0) and ST(Index) swap.
        Exchange,
        // C0, C2 and C3 compare ST(0) with Place.
        Compare,
        // Place becomes the status word; the control word is loaded from it, or stored.
        StoreStatus,
        LoadControl,
        StoreControl,
        // TOP moves, and nothing else: FINCSTP and FDECSTP, and FFREEP, which bIL, keeping
        // no tags, does not tell from FINCSTP.
        IncrementTop,
        DecrementTop,
        // ST(Index) tagged empty; every register tagged empty, as EMMS does.
        Free,
        FreeAll
    };

    enum class X87Place : std::uint8_t
    {
        // ST(Index), before the instruction's push or pops.
        Stack,
        // Memory at Address, of each format.
        Real32,
        Real64,
        Real80,
        Integer16,
        Integer32,
        Integer64,
        // AX.
        Accumulator,
        // The constants the FLD constants push.
        Zero,
        One,
        Pi,
        Log2E,
        Log2Ten,
        Log10Two,
        Ln2
    };

    struct X87Match
    {
        X87Operation Operation = X87Operation::Load;
        X87Place Place = X87Place::Stack;
        std::uint32_t Index = 0;
        std::uint32_t Target = 0;
        bool Reversed = false;
        // The value of the memory operand's address.
        std::uint32_t Address = 0;
        // How many registers the instruction pops after.
        std::uint32_t Pops = 0;
    };

    // Whether block, lifted from one guest instruction that goes on at next, is an x87
    // instruction as Lifter::x87 lifts it that the host's x87 runs as one instruction.
    std::optional<X87Match> matchX87(const bil::Block& block, Address next);
}
