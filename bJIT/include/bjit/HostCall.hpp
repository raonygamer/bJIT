#pragma once

#include <bjit/Execution.hpp>
#include <bjit/Export.hpp>
#include <bjit/Memory.hpp>

#include <cstdint>
#include <functional>
#include <span>

namespace bjit
{
    // How a bound function receives its arguments and who removes them from the stack.
    enum class CallingConvention : std::uint8_t
    {
        // Arguments on the stack; the callee removes them.
        Stdcall,
        // Arguments on the stack; the caller removes them.
        Cdecl,
        // The first two arguments in ECX and EDX, the rest on the stack; the callee removes them.
        Fastcall
    };

    // The title's general purpose registers, in i386 encoding order.
    enum class Register : std::uint8_t
    {
        EAX,
        ECX,
        EDX,
        EBX,
        ESP,
        EBP,
        ESI,
        EDI
    };

    enum class TitleCallStatus : std::uint8_t
    {
        // The title function returned; its result is in EAX and EDX.
        Returned,
        // The title unwound past the host function, as SEH and C++ exception handling do,
        // and continues there. The host function must return at once without touching
        // the frame.
        Escaped,
        // The thread stopped. The host function must return at once.
        Stopped
    };

    struct TitleCallResult
    {
        TitleCallStatus Status;
        std::uint32_t EAX;
        std::uint32_t EDX;
    };

    // Runs title code on the thread of a host call. Implemented by bJIT.
    class TitleCaller
    {
    public:
        virtual TitleCallResult callTitle(Address function, std::span<const std::uint32_t> arguments) = 0;

    protected:
        ~TitleCaller() = default;
    };

    // A title thread's call into a host function. The thread is suspended in the call: its
    // stack holds the return address and then the stack arguments. After the function
    // returns, bJIT returns to the caller as the calling convention requires, unless the
    // function ended the thread.
    class CallFrame
    {
    public:
        BJIT_API CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, TitleCaller* caller = nullptr) noexcept;

        // Argument index, counting from zero, as a 32-bit value. A 64-bit argument takes
        // two consecutive indices, low half first.
        BJIT_API std::uint32_t argument(std::uint32_t index) const noexcept;

        // Sets the 32-bit result in EAX.
        BJIT_API void returns(std::uint32_t value) noexcept;
        // Sets the 64-bit result in EDX:EAX.
        BJIT_API void returns64(std::uint64_t value) noexcept;

        // The register's value, which the function may change.
        BJIT_API std::uint32_t& registerValue(Register reg) noexcept;

        BJIT_API Address returnAddress() const noexcept;

        ThreadID thread() const noexcept
        {
            return m_Thread;
        }

        CallingConvention convention() const noexcept
        {
            return m_Convention;
        }

        // Calls the title function at function on this thread, with arguments pushed as
        // stdcall and cdecl expect, and returns when it returns. The function may call host
        // functions in turn. The thread's registers are restored afterwards, except EAX and
        // EDX, which are in the result. Fails as Stopped when the frame has no caller.
        BJIT_API TitleCallResult call(Address function, std::span<const std::uint32_t> arguments);

        // Whether a title call escaped or stopped, after which the frame no longer
        // describes the call and returns() does nothing.
        bool ended() const noexcept
        {
            return m_Ended;
        }

        // Ends the calling thread instead of returning to the caller.
        void exitThread() noexcept
        {
            m_ExitsThread = true;
        }

        bool exitsThread() const noexcept
        {
            return m_ExitsThread;
        }

    private:
        std::span<std::uint32_t, 8> m_Registers;
        TitleCaller* m_Caller;
        ThreadID m_Thread;
        CallingConvention m_Convention;
        bool m_ExitsThread = false;
        bool m_Ended = false;
    };

    // A host function bound to a title address. It runs on the calling title thread's host
    // thread, possibly on several threads at once.
    using HostFunction = std::move_only_function<void(CallFrame&) const>;
}
