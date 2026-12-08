#pragma once

#include "translate/DecodedInstruction.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace bjit
{
    // Which of a block's stores mark the pages they write, and how: see amd64/WriteMarks.hpp and
    // aarch64/Translator.cpp.
    //
    // Stores through the same base and index, which the block does not change between them,
    // are marked once, after the last of them, as long as they all lie within a page's
    // length: the pages of the first byte of the lowest and the last byte of the highest
    // are then exactly the pages they wrote. The stores before the last are not marked
    // themselves. Their marks come later than each store's own would, but before the block
    // leaves, and translated code only leaves a block midway when its thread stops.
    //
    // A watched instruction ends what was gathered, as its hook may read the marks.
    struct MarkPlan
    {
        enum class Kind : std::uint8_t
        {
            // The store marks the pages it writes, if any.
            Own,
            // A later store marks the pages this one writes.
            Later,
            // After the store, the pages of [operand's address with First as its
            // displacement, that + Size) are marked, its own among them.
            Span
        };

        Kind Mark = Kind::Own;
        std::int32_t First = 0;
        std::int32_t Size = 0;

        // A plan for each of the block's instructions.
        static std::vector<MarkPlan> plan(std::span<const DecodedInstruction> block);
    };
}
