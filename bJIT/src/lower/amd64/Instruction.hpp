#pragma once

#include <cstddef>
#include <cstdint>

namespace bjit::lower::amd64
{
    // amd64's instructions as the lowering has them, each the code of a lower::Instruction
    // of the host's. An instruction's Width is the bits its operands are, but where one
    // says otherwise. What each does with its operands is in the host description
    // (Host.cpp), and how it is encoded in Encoder.cpp.
    enum class Code : std::uint16_t
    {
        // Operand 0 becomes operand 1.
        Mov,
        // Operand 0, as 32 bits, becomes operand 1's Width bits, 8 or 16, zero-extended.
        MovZeroExtend,
        // Operand 0 becomes itself and operand 1, added and so on.
        Add,
        Sub,
        And,
        Or,
        Xor,
        // Operand 0 becomes its complement, and its negation.
        Not,
        Neg,
        Count
    };

    constexpr std::size_t CodeCount = static_cast<std::size_t>(Code::Count);

    constexpr std::uint16_t codeOf(Code code) noexcept
    {
        return static_cast<std::uint16_t>(code);
    }
}
