#pragma once

#include <bjit/Execution.hpp>
#include <bjit/Export.hpp>
#include <bjit/Memory.hpp>
#include <bjit/MoveOnlyFunction.hpp>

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

    // What a host function declares it leaves alone, through everything it calls, which
    // spares its calls keeping it from the function. LeavesX87: the x87's registers, stack
    // and control and status words, which a call then leaves the guest's in the host's as
    // translated code has them, where storing and loading them costs more than most
    // calls. A debug build compares the whole x87 state around every such call, and stops
    // the thread where it changed.
    struct HostTraits
    {
        bool LeavesX87 = false;
    };

    // The guest's general purpose registers, in i386 encoding order.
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

    enum class GuestCallStatus : std::uint8_t
    {
        // The guest function returned; its result is in EAX and EDX.
        Returned,
        // The guest unwound past the host function, as SEH and C++ exception handling do,
        // and continues there. The host function must return at once without touching
        // the frame.
        Escaped,
        // The thread stopped. The host function must return at once.
        Stopped
    };

    struct GuestCallResult
    {
        GuestCallStatus Status;
        std::uint32_t EAX;
        std::uint32_t EDX;
    };

    // A register a guest function takes an argument in, and the argument.
    struct RegisterValue
    {
        bjit::Register Register;
        std::uint32_t Value;
    };

    class CallFrame;

    // Runs guest code on the thread of a host call. Implemented by bJIT.
    class GuestCaller
    {
    public:
        virtual GuestCallResult call(Address function, std::span<const std::uint32_t> arguments) = 0;
        // Runs what the frame's host function stands in for; see CallFrame::callOriginal.
        virtual GuestCallResult callOriginal(CallFrame& frame) = 0;

    protected:
        ~GuestCaller() = default;
    };

    // A guest thread's call into a host function. The thread is suspended in the call: its
    // stack holds the return address and then the stack arguments. After the function
    // returns, bJIT returns to the caller as the calling convention requires, unless the
    // function ended the thread.
    class CallFrame
    {
    public:
        BJIT_API CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, GuestCaller* caller = nullptr) noexcept;
        // For bJIT: a host function bound at function, the layer'th of those there.
        BJIT_API CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, GuestCaller* caller, Address function, const void* chain, std::uint32_t layer) noexcept;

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

        // Calls the guest function at function on this thread, with arguments pushed as
        // stdcall and cdecl expect, and returns when it returns. The function may call host
        // functions in turn. The thread's registers are restored afterwards, except EAX and
        // EDX, which are in the result. Fails as Stopped when the frame has no caller.
        BJIT_API GuestCallResult call(Address function, std::span<const std::uint32_t> arguments);

        // Runs what the host function stands in for, on the same frame: the host function
        // hooked there before it, or else the guest's own code at the address, which sees
        // the caller's return address, arguments and registers as they are now. Once it
        // returns, the registers are as it left them, ESP as before the call, and EAX and
        // EDX also in the result. A host function may call it any number of times.
        BJIT_API GuestCallResult callOriginal();

        // The guest address the host function is bound at; 0 for a frame bJIT did not make.
        Address function() const noexcept
        {
            return m_Function;
        }

        // For bJIT: the host functions bound at function(), and this one's place among them.
        const void* chain() const noexcept
        {
            return m_Chain;
        }

        std::uint32_t layer() const noexcept
        {
            return m_Layer;
        }

        // For bJIT: marks the frame as ended by a guest call that escaped or stopped.
        void endedBy(GuestCallStatus status) noexcept
        {
            m_Ended = m_Ended || status != GuestCallStatus::Returned;
        }

        // Whether a guest call escaped or stopped, after which the frame no longer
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
        GuestCaller* m_Caller;
        Address m_Function = 0;
        const void* m_Chain = nullptr;
        std::uint32_t m_Layer = 0;
        ThreadID m_Thread;
        CallingConvention m_Convention;
        bool m_ExitsThread = false;
        bool m_Ended = false;
    };

    // A host function bound to a guest address. It runs on the calling guest thread's host
    // thread, possibly on several threads at once.
    using HostFunction = MoveOnlyFunction<void(CallFrame&) const>;
}
