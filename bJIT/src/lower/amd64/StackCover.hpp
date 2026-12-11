#pragma once

#include "bil/Block.hpp"
#include "lower/StackCover.hpp"

#include <expected>
#include <span>

namespace bjit::lower::amd64
{
    // What the x87 does in place on the guest's entries, each the role of the operation
    // that is its root: see docs/lowering.md, "Resident, the block computes in place".
    enum class StackIdiom : StackRole
    {
        // popstate: the top popped, once for each entry.
        Drop = FirstStackIdiom,
        // holdstate of no entry: every entry freed, those in the host's stack and those
        // in the context, the top kept.
        FreeEntries,
        // pushstate of an entry read from the top: a copy of it pushed.
        PushEntry,
        // setstatefromtop of the top's value: the entry becomes it.
        StoreTop,
        // pushstate of an f32 or an f64 made an f80, of a signed integer of 16, 32 or
        // 64 bits made one, and of a constant: that pushed, from memory. The value
        // pushed is taken where the push reads it.
        PushWidened,
        PushConverted,
        PushConstant,
        // fconvert of the top's value to an f32 or an f64: the top stored as one.
        NarrowTop,
        // setstatefromtop of entry k's value to the top, or the top's to entry k, with
        // the other written next with the first's value: the two exchanged, the
        // second's role Exchanged.
        Exchange,
        Exchanged,
        // setstatefromtop of the top's value negated, made absolute, its square root or
        // rounded to an integer: that computed on the top.
        ComputeTop,
        // setstatefromtop of an f80's sum, difference, product or quotient of the
        // entry it writes and the top, where one of the two is the top: with the other
        // an entry, an f32 or an f64 made an f80, or a signed integer of 16 or 32 bits
        // made one. Reversed where the top is the first operand of the two and the
        // entry written is not, or where the top is written and is the second.
        ComputeEntry,
        ComputeEntryReversed,
        ComputeFloat,
        ComputeFloatReversed,
        ComputeInteger,
        ComputeIntegerReversed,
        // fcmp of two entries, one of them the top: the flags of the top against the
        // other, with the top the first operand or the second.
        CompareTopFirst,
        CompareTopSecond,
        // fcmp of the top, the first operand, and what the x87 takes from memory: an
        // f32 or an f64 made an f80, or a signed integer of 16 or 32 bits made one. The
        // status word's condition bits of the two.
        CompareFloat,
        CompareInteger,
        // ftoi of the top rounded by the control word's RC, of 16 or 32 bits; of any,
        // where the next operation of the stack pops it; and ftoi of the top itself,
        // truncated, so. Popped is that pop's: the instruction of the ftoi pops, as
        // IntoSecondPopping's does.
        ConvertTop,
        ConvertTopPopped,
        TruncateTopPopped,
        Popped,
        // getstate of the stack's top: the context's, less the entries the host's
        // stack holds there.
        ReadTop,
        // setstatefromtop of the top's value made the top scaled by entry 1's, truncated
        // to an integer, as fscale makes it.
        ScaleTop,
        // With transcendentals, those of the host's own instructions, the vendor's in
        // their last bits. setstatefromtop of the top's sine, cosine, or its 2 to the
        // power less one, rounded by the control word: fsin, fcos, f2xm1.
        TranscendentalTop,
        // setstatefromtop of the top's tangent, or its sine, with the next operation of
        // the stack a push of 1, or of the cosine of what the sine is of, which nothing
        // between sees: fptan and fsincos, which push those. Pushed is that push's.
        TangentPushing,
        SineCosinePushing,
        Pushed,
        // setstatefromtop of entry 1's value made the product of entry 1 and the base 2
        // logarithm of the top, or of the top plus one, or the arctangent of entry 1 over
        // the top, rounded by the control word, with the next operation of the stack a
        // pop of the top, which nothing between sees: fyl2x, fyl2xp1 and fpatan, which
        // pop it. The pop's role is Popped.
        IntoSecondPopping,
    };

    constexpr StackRole roleOf(StackIdiom idiom) noexcept
    {
        return static_cast<StackRole>(idiom);
    }

    // Host::CoverStack, amd64's.
    std::expected<StackCover, StackRefusal> coverStack(const bil::Block& code, std::span<const Marker> markers, bool transcendentals);
}
