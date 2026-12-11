#pragma once

#include <array>
#include <cstddef>

namespace bjit
{
    // How many of the guest's x87 entries lowered code may hold in the host's stack, and
    // one: the thunks that move them between the two are numbered by how many they move.
    inline constexpr std::size_t StackThunkCount = 9;

    // The execution stubs' code that moves the top entries of the guest's floating-point
    // stack between the context and the host's own, by how many: null at none, and on hosts
    // without a stack of their own. See ExecutionStubTable.
    struct StackThunks
    {
        // Called: they move that many and keep every register, the flags and the host's
        // floating-point control word.
        std::array<void*, StackThunkCount> Store{};
        std::array<void*, StackThunkCount> Load{};
        // Jumped to: the stubs' exit, and its entry that stores the status flags from the
        // host's first, null where it has none, once Store has stored that many, with the
        // count in ThreadContext::ExitDepth.
        std::array<void*, StackThunkCount> Exit{};
        std::array<void*, StackThunkCount> ExitStatus{};
    };
}
