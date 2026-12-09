#pragma once

#include "lower/Block.hpp"

#include <cstdint>
#include <optional>
#include <span>

namespace bjit::lower
{
    // Appends virtual registers and instructions to a block. What it appends is as the
    // caller gave it: Verifier says whether the block holds.
    class Builder
    {
    public:
        explicit Builder(Block& block) noexcept :
            m_Block(block)
        {
        }

        // A new virtual register for a bIL value of type, and its number.
        std::uint32_t add(bil::Type type);

        // to becomes from.
        void copy(Operand to, Operand from, std::uint32_t operation = NoOperation);

        void marker(const Marker& marker);

        // The generic form of a bIL operation: its handler's call, with its result's and its
        // operands' virtual registers.
        void call(const GenericCall& call, std::optional<std::uint32_t> result, std::span<const std::uint32_t> operands, std::uint32_t operation);

        void exit(ExitCode code, ExitCondition condition, std::uint32_t operation = NoOperation);

    private:
        Block& m_Block;
    };
}
