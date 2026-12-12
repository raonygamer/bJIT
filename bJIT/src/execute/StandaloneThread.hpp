#pragma once

#include "guest/Reservation.hpp"

#include <bjit/Execution.hpp>

namespace bjit
{
    // A stack and a minimal processor control region in guest memory, for running a guest
    // without a kernel. A kernel lays out its threads' memory itself.
    class StandaloneThread
    {
    public:
        // Prepares a thread that starts at startAddress and returns to ThreadExitAddress.
        // Its memory is placed in the free guest space from searchFrom on.
        static Result<StandaloneThread> create(guest::Address startAddress, std::uint32_t stackSize, guest::Address searchFrom);

        const ThreadStart& start() const noexcept
        {
            return m_Start;
        }

    private:
        StandaloneThread() = default;

        guest::Reservation m_Stack;
        guest::Reservation m_ControlRegion;
        ThreadStart m_Start{};
    };
}
