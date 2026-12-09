#pragma once

#include "bil/Block.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <functional>
#include <optional>

// The shapes Lifter::string writes, recognized whole: a lowering that has the host's own
// string instructions runs one in place of the lifted operations, and of their pass per element.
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

    // Whether value is slot's as the instruction starts, where the passes forwarded it from
    // before the instruction's operations.
    using EntryTest = std::function<bool(std::uint32_t value, std::uint32_t slot)>;

    // Whether block, lifted from one guest instruction that goes on at next, is a string
    // instruction as Lifter::string lifts it, with its source in the flat segment.
    std::optional<StringMatch> matchString(const bil::Block& block, Address next);

    // The same of the operations of one instruction from first up to end, within a block the passes
    // may have optimized: values from before first are its registers' where entry says so,
    // its step a constant where DF was known, and writes nothing reads may be gone. The
    // instruction's operations end the block only where it is repeated or the last.
    std::optional<StringMatch> matchString(const bil::Block& block, std::uint32_t first, std::uint32_t end, Address next, const EntryTest& entry);
}
