#pragma once

#include <bjit/Error.hpp>

namespace bjit::execute
{
    /// The stack the fault handler runs on for the thread that creates it, while it exists.
    /// Translated code runs on the guest's stack, which may be the one that failed, so on
    /// POSIX each thread that runs guest code needs one. Windows delivers exceptions on the
    /// faulting stack and needs none.
    class FaultStack
    {
    public:
        /// Makes the calling thread's fault stack and installs it as the thread's signal
        /// stack. Does nothing on Windows.
        ///
        /// @return The stack, or OutOfMemory where it cannot be allocated or installed.
        static Result<FaultStack> Create();

        /// Makes an empty fault stack, which holds no stack.
        FaultStack() = default;
        /// Takes another fault stack's stack, leaving it empty.
        ///
        /// @param other The fault stack to take from.
        FaultStack(FaultStack&& other) noexcept;
        /// Releases this fault stack's stack and takes another's, leaving it empty.
        ///
        /// @param other The fault stack to take from.
        /// @return This fault stack.
        FaultStack& operator=(FaultStack&& other) noexcept;
        FaultStack(const FaultStack&) = delete;
        FaultStack& operator=(const FaultStack&) = delete;
        /// Releases the stack.
        ~FaultStack();

    private:
        /// Uninstalls the signal stack and frees it, leaving the fault stack empty. Must run
        /// on the thread that created the stack.
        void Release() noexcept;

        void* stack = nullptr; ///< The signal stack's memory, or null.
    };
}
