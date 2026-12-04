#pragma once

#include <bjit/Error.hpp>

namespace bjit
{
    // The stack the fault handler runs on for the thread that creates it, while it exists.
    // Translated code runs on the title's stack, which may be the one that failed, so on
    // POSIX each thread that runs title code needs one. Windows delivers exceptions on the
    // faulting stack and needs none.
    class FaultStack
    {
    public:
        static Result<FaultStack> create();

        FaultStack() = default;
        FaultStack(FaultStack&& other) noexcept;
        FaultStack& operator=(FaultStack&& other) noexcept;
        FaultStack(const FaultStack&) = delete;
        FaultStack& operator=(const FaultStack&) = delete;
        ~FaultStack();

    private:
        void release() noexcept;

        void* m_Stack = nullptr;
    };
}
