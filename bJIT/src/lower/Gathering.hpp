#pragma once

#include "bil/Block.hpp"

#include <array>
#include <cstdint>

namespace bjit::lower
{
    // A tree of ors that gathers bits of one flags value: two or more of its leaves are a
    // flag bit of Flags zero-extended, `zext(flagbit(F, b))`, or that shifted left by a
    // constant, `shl(zext(flagbit(F, b)), c)`, each as far from the bit's own place in
    // the flags, b, as the others: c - b is Distance. Its value is then the flags' bits
    // at Mask, moved by Distance, or'd with its other leaves, Others. Inner holds the
    // operations of the tree below its root that only the tree reads: its inner ors,
    // and the leaves' shifts and extensions, which a form that gathers folds.
    struct GatheredBits
    {
        static constexpr std::uint32_t MaxOthers = 2;
        static constexpr std::uint32_t MaxInner = 24;

        bool Found = false;
        std::uint32_t Flags = 0;
        std::uint64_t Mask = 0;
        std::int32_t Distance = 0;
        std::array<std::uint32_t, MaxOthers> Others{};
        std::uint32_t OtherCount = 0;
        std::array<std::uint32_t, MaxInner> Inner{};
        std::uint32_t InnerCount = 0;
    };

    // The bits the or at root gathers, where it is such a tree's root; Found false where
    // it is not.
    GatheredBits gatheredBitsOf(const bil::Block& code, std::uint32_t root);
}
