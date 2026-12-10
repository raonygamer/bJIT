#pragma once

#include "lower/Block.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace bjit::lower
{
    // What an operation of a bIL block is to a host that keeps the guest's stack in its
    // own and computes on it in place: nothing of the stack's, a value an instruction
    // of the host's reads where it is on the stack, or the root of an idiom, by the
    // host's own number for it, from FirstStackIdiom.
    using StackRole = std::uint8_t;

    // Nothing of the stack's: the operation neither names it nor has a value of its
    // registers' type.
    constexpr StackRole NoStackRole = 0;
    // A value every operation that reads it takes where it is on the host's stack: it
    // has no register, and no instruction of its own.
    constexpr StackRole TakenOnStack = 1;
    // The first of a host's idioms.
    constexpr StackRole FirstStackIdiom = 2;

    // The role of each of a block's operations, where every one that names the stack or
    // computes with its values has an instruction of the host's that does it in place.
    struct StackCover
    {
        std::vector<StackRole> Of;
    };

    // Why a block has no such cover: the first operation the host has no instruction
    // in place for, and what of it.
    struct StackRefusal
    {
        std::uint32_t Operation = NoOperation;
        std::string_view Reason;
    };
}
