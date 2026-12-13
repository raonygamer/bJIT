#pragma once

#include <bjit/Error.hpp>

namespace bjit::execute
{
    /// Stack space for handling faults even when translated calls have filled the host
    /// stack. POSIX uses an alternate signal stack. Windows reserves space for exception
    /// handling on the thread's own stack.
    class FaultStack
    {
    public:
        /// Installs the calling thread's signal stack on POSIX or requests its minimum
        /// stack guarantee on Windows. Windows retains that guarantee for the thread.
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
