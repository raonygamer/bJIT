#pragma once

#include "lower/Block.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <vector>

namespace bjit::lower
{
    // Of Liveness::LastRead: no instruction reads the register.
    constexpr std::uint32_t NeverRead = UINT32_MAX;

    // Where the values of a block are still needed, for allocation: a virtual register's,
    // and what a home holds of guest state.
    //
    // A block's jumps go forward only, so a virtual register is needed up to the last
    // instruction that reads it, in the block's order, whichever way the block is gone
    // through. Where a label is, fewer are live: those that some way on from the label
    // reads before writing. A home is another matter: an instruction after a label may read what the
    // home held before a write that the jump to the label goes past. So a home's is by the
    // ways through the block: it is live after an instruction where some way on from it
    // reads the home before writing it. A home is read by a copy from it, by an exit that
    // leaves by a linked jump or to a computed address, which the next block is entered
    // from with every home, and around a hooked or watched instruction; and an access
    // that may fault goes on at its landing, with what is read there.
    struct Liveness
    {
        // By a virtual register's number: the last instruction that reads it.
        std::vector<std::uint32_t> LastRead;
        // By an instruction's number: the homes live after it, a bit each by the home's
        // number among the host's. A home past the mask's bits counts as live throughout.
        std::vector<std::uint64_t> HomesAfter;
        // By a label's number, LabelWords words each: the virtual registers live where
        // the label is, a bit each by the register's number. What goes to a label, and
        // what falls into it, has those where the label expects them.
        std::vector<std::uint64_t> AtLabel;
        std::size_t LabelWords = 0;

        // Whether the register is live where the label is.
        bool liveAt(std::uint32_t label, std::uint32_t reg) const noexcept
        {
            return (AtLabel[label * LabelWords + reg / MaskBits] >> reg % MaskBits & 1) != 0;
        }

        // Whether an instruction after index reads the register.
        bool readAfter(std::uint32_t reg, std::uint32_t index) const noexcept
        {
            return LastRead[reg] != NeverRead && LastRead[reg] > index;
        }

        // Whether the home is live after the instruction at index.
        bool homeLiveAfter(std::size_t home, std::uint32_t index) const noexcept
        {
            return home >= MaskBits || (HomesAfter[index] >> home & 1) != 0;
        }

        // Whether the home holds nothing needed after each of the instructions first to
        // last: a value may be in it from after first until an instruction after last
        // writes it.
        bool homeFree(std::size_t home, std::uint32_t first, std::uint32_t last) const noexcept
        {
            for (std::uint32_t index = first; index <= last; index++)
            {
                if (homeLiveAfter(home, index))
                {
                    return false;
                }
            }
            return true;
        }

        static constexpr std::size_t MaskBits = 64;
    };

    // The liveness of the block's registers and of the host's homes in it, at any stage
    // before the block is placed. With stopped, a fault's landing needs nothing of the
    // homes: the fault stops its thread with the guest's state as it is found there, see
    // LoweringOptimization::Found.
    Liveness liveness(const Block& block, const Host& host, bool stopped = false);

    // The same found into found, whose vectors keep what they hold: found again, it
    // allocates nothing once it has been of a block as large.
    void liveness(const Block& block, const Host& host, bool stopped, Liveness& found);
}
