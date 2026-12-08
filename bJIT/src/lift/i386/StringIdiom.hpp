#pragma once

#include "bil/Block.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <optional>

// The shapes Lifter::string writes, recognized whole: a lowering that has the host's own
// string instructions runs one in place of the lifted ops, and of their pass per element.
namespace bjit::lift
{
    enum class StringOperation : std::uint8_t
    {
        Move,
        Store,
        Load,
        Compare,
        Scan
    };

    enum class StringRepeat : std::uint8_t
    {
        None,
        // REP: while ECX is not zero.
        Always,
        // REPE and REPNE: also while ZF is set, or clear.
        WhileEqual,
        WhileNotEqual
    };

    struct StringMatch
    {
        StringOperation Operation = StringOperation::Move;
        StringRepeat Repeat = StringRepeat::None;
        // The element's size in bytes.
        std::uint32_t Size = 0;
    };

    // Whether block, lifted from one title instruction that goes on at next, is a string
    // instruction as Lifter::string lifts it, with its source in the flat segment.
    std::optional<StringMatch> matchString(const bil::Block& block, Address next);
}
