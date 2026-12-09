#pragma once

#include "lower/Block.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace bjit::lower
{
    // A part of guest state that the execution stubs carry in a register of the host's: at
    // Register on a block's edges, and Size bytes at Offset in the thread's context
    // otherwise.
    struct Home
    {
        HostRegister Register;
        std::uint32_t Offset = 0;
        std::uint8_t Size = 0;
    };

    // An instruction of the host's, as the stages that are not the host's own know it: its
    // name, for dumps and logs, and what it does with each of its operands.
    struct HostInstruction
    {
        std::string_view Name;
        std::uint8_t OperandCount = 0;
        std::array<Access, MaxOperandCount> Accesses{};
        // The bits each operand is, where they are not the instruction's Width: zero where
        // they are.
        std::array<std::uint8_t, MaxOperandCount> Widths{};

        constexpr std::uint8_t widthOf(std::uint32_t operand, std::uint8_t width) const noexcept
        {
            return Widths[operand] != 0 ? Widths[operand] : width;
        }
    };

    // The fewest bits an instruction writes a general register with: a narrower write
    // would leave the register's other bits, which a virtual register holds as zero.
    constexpr std::uint8_t NarrowestRegisterWrite = 32;

    // What the stages that are not a host's own know of the host they lower for. Each
    // host's is in its folder: amd64/Host.cpp.
    struct Host
    {
        std::string_view Name;
        // The host's instructions, by their codes.
        std::span<const HostInstruction> Instructions;
        // For each register class, the registers an instruction's operands are in while it
        // runs where their virtual registers are in spill slots, in the operands' order:
        // none of them holds anything between two instructions.
        std::array<std::span<const HostRegister>, RegisterClassCount> Temporaries;
        // The register that holds the thread's context.
        HostRegister Context;
        // In the order they are stored to the context, and loaded from it in reverse: the
        // flags last to load, as loading the others leaves them.
        std::span<const Home> Homes;
        // The control registers, and where the context has the values host code runs with,
        // rather than the guest's.
        Home VectorControl;
        Home FloatControl;
        // A register's name, for dumps and logs.
        std::string_view (*RegisterName)(HostRegister reg) = nullptr;
    };
}
