#pragma once

#include "lower/Block.hpp"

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

    // What the stages that are not a host's own know of the host they lower for. Each
    // host's is in its folder: amd64/Host.cpp.
    struct Host
    {
        std::string_view Name;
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
