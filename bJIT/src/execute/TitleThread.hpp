#pragma once

#include "execute/ThreadContext.hpp"
#include "memory/AddressReservation.hpp"

#include <memory>

namespace bjit
{
    // Returning to this address ends the thread. It lies in the Xbox flash ROM window,
    // which titles never execute.
    constexpr Address ThreadExitAddress = 0xFFFFFFF0;

    // A title thread's stack and processor control region, in title memory, and its context.
    class TitleThread
    {
    public:
        // Creates a thread that starts at startAddress and returns to ThreadExitAddress.
        // Its memory is placed in the free title space from searchFrom on.
        static Result<TitleThread> create(Address startAddress, std::uint32_t stackSize, Address searchFrom);

        ThreadContext& context() noexcept
        {
            return *m_Context;
        }

    private:
        TitleThread() = default;

        AddressReservation m_Stack;
        AddressReservation m_ControlRegion;
        // Stable, because translated code addresses it.
        std::unique_ptr<ThreadContext> m_Context;
    };
}
