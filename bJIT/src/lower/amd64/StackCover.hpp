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
    };

    constexpr StackRole roleOf(StackIdiom idiom) noexcept
    {
        return static_cast<StackRole>(idiom);
    }

    // Host::CoverStack, amd64's.
    std::expected<StackCover, StackRefusal> coverStack(const bil::Block& code, std::span<const Marker> markers);
}
