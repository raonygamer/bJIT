#pragma once

#include "lower/Block.hpp"
#include "lower/Host.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace bjit::lower
{
    // What orders a block's instructions. The instructions are in groups, each a run of
    // them that stays whole and in its order: one that reads the host's flags and names no
    // flags register reads them as the instruction before left them, so it stays with the
    // one that wrote them and all between. A group stays after the groups before it that
    // it depends on:
    //
    // - data: it reads a register one of them writes, or writes one that it reads or
    //   writes. A flags register is one: a read by its name stays after what leaves it,
    //   wherever the host's flags have gone by then, which is Settle's to mend;
    // - memory: the same of the bytes of the thread's context, and of all other memory
    //   as one place;
    // - homes: the same of a general or a vector register that is a part of guest
    //   state's home, which holds that part and nothing else;
    // - faults: an access that may fault leaves the block there, with guest state as it
    //   is, so nothing that writes memory or a home crosses it, nor another such access;
    // - ordering points: nothing crosses a marker, a call, an exit, a label, a jump to
    //   one, or a copy of any other register of the host's own: the flags, a control
    //   register, the exit's target.
    //
    // Any order of the groups that has each after those it depends on does what the
    // block does.
    struct Dependence
    {
        // Each group's first instruction, in the block's order, and after the last, the
        // block's instruction count.
        std::vector<std::uint32_t> Starts;
        // For each group, where its dependencies start in Earlier, and after the last,
        // Earlier's size.
        std::vector<std::uint32_t> Offsets;
        // The groups each group depends on, ascending and each once.
        std::vector<std::uint32_t> Earlier;

        std::uint32_t groupCount() const noexcept
        {
            return static_cast<std::uint32_t>(Offsets.size() - 1);
        }

        std::span<const std::uint32_t> earlierOf(std::uint32_t group) const noexcept
        {
            return std::span(Earlier).subspan(Offsets[group], Offsets[group + 1] - Offsets[group]);
        }
    };

    // The dependence of the block's instructions, which are as Cover left them: over
    // virtual registers.
    Dependence dependence(const Block& block, const Host& host);

    // The same found into found, whose vectors keep what they hold: found again, it
    // allocates nothing once it has been of a block as large.
    void dependence(const Block& block, const Host& host, Dependence& found);

    // Whether order is the dependence's groups, each once, and each after those it
    // depends on.
    bool holds(const Dependence& dependence, std::span<const std::uint32_t> order);
}
