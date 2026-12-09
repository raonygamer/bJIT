#pragma once

#include "lift/i386/StringIdiom.hpp"

#include <asmjit/x86.h>

#include <array>
#include <cstdint>

// The host's string instructions, by the operation lift::matchString finds in a guest
// instruction's operations.
namespace bjit::lower::amd64
{
    // A string instruction's operands, in the host instruction's order.
    enum class StringOperand : std::uint8_t
    {
        Source,
        Destination,
        Accumulator
    };

    struct StringForm
    {
        asmjit::InstId Id;
        StringOperand First;
        StringOperand Second;
    };

    // AL, AX and EAX, by the log2 of the element's size.
    inline const asmjit::x86::Gp AccumulatorRegister[] = { asmjit::x86::al, asmjit::x86::ax, asmjit::x86::eax };

    // By lift::StringOperation.
    inline constexpr std::array<StringForm, 5> StringFormTable = { {
        { asmjit::x86::Inst::kIdMovs, StringOperand::Destination, StringOperand::Source },
        { asmjit::x86::Inst::kIdStos, StringOperand::Destination, StringOperand::Accumulator },
        { asmjit::x86::Inst::kIdLods, StringOperand::Accumulator, StringOperand::Source },
        { asmjit::x86::Inst::kIdCmps, StringOperand::Source, StringOperand::Destination },
        { asmjit::x86::Inst::kIdScas, StringOperand::Accumulator, StringOperand::Destination },
    } };

    constexpr const StringForm& stringFormOf(lift::StringOperation operation) noexcept
    {
        return StringFormTable[static_cast<std::size_t>(operation)];
    }
}
