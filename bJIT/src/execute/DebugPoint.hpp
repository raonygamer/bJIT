#pragma once

#include <bjit/guest/Execution.hpp>

#include <atomic>
#include <cstddef>

namespace bjit::execute
{
    /// Control flow of an instruction about to run.
    enum class DebugFlow : std::uint8_t
    {
        Other, ///< No call stack change.
        Call,  ///< Call with a continuation at HookNext.
        Return ///< Return to a caller.
    };

    /// One byte per low address slot, checked by generated code. A positive probe still
    /// requires an exact guest address and thread match in the debugger.
    inline constexpr std::size_t ProbeCount = 4096;
    static_assert(sizeof(std::atomic<std::uint8_t>) == 1 && std::atomic<std::uint8_t>::is_always_lock_free);

    /// @param address Guest instruction address.
    /// @return Byte displacement into the current thread's probe table.
    constexpr std::size_t ProbeIndex(guest::Address address) noexcept
    {
        return address % ProbeCount;
    }
}
