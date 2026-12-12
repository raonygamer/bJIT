#pragma once

#include <bjit/Export.hpp>
#include <bjit/MoveOnlyFunction.hpp>
#include <bjit/guest/Execution.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <functional>
#include <span>

namespace bjit::guest
{
    /// How a bound function receives its arguments and who removes them from the stack.
    enum class CallingConvention : std::uint8_t
    {
        Stdcall, ///< Arguments on the stack; the callee removes them.
        Cdecl,   ///< Arguments on the stack; the caller removes them.
        /// The first two arguments in ECX and EDX, the rest on the stack; the callee removes
        /// them.
        Fastcall
    };

    /// The guest's general purpose registers, in i386 encoding order.
    enum class Register : std::uint8_t
    {
        EAX, ///< EAX.
        ECX, ///< ECX.
        EDX, ///< EDX.
        EBX, ///< EBX.
        ESP, ///< ESP.
        EBP, ///< EBP.
        ESI, ///< ESI.
        EDI  ///< EDI.
    };

    /// How a guest call from host code ended.
    enum class CallStatus : std::uint8_t
    {
        Returned, ///< The guest function returned; its result is in EAX and EDX.
        /// The guest unwound past the host function, as SEH and C++ exception handling do,
        /// and continues there. The host function must return at once without touching
        /// the frame.
        Escaped,
        Stopped ///< The thread stopped. The host function must return at once.
    };

    /// The outcome of a guest call from host code.
    struct CallResult
    {
        CallStatus Status; ///< How the call ended.
        std::uint32_t EAX; ///< EAX as the guest function returned it; 0 unless it returned.
        std::uint32_t EDX; ///< EDX as the guest function returned it; 0 unless it returned.
    };

    /// A register a guest function takes an argument in, and the argument.
    struct RegisterValue
    {
        guest::Register Register; ///< The register.
        std::uint32_t Value;      ///< The argument.
    };

    class CallFrame;

    /// Runs guest code on the thread of a host call. Implemented by bJIT.
    class Caller
    {
    public:
        /// Calls a guest function on the thread; see CallFrame::Call.
        ///
        /// @param function The guest function's address.
        /// @param arguments Its stack arguments, first argument first.
        /// @return How the call ended, and EAX and EDX where it returned.
        virtual CallResult Call(Address function, std::span<const std::uint32_t> arguments) = 0;

        /// Runs what the frame's host function stands in for; see CallFrame::CallOriginal.
        ///
        /// @param frame The frame of the host function.
        /// @return How the call ended, and EAX and EDX where it returned.
        virtual CallResult CallOriginal(CallFrame& frame) = 0;

    protected:
        /// Not destroyed through this interface.
        ~Caller() = default;
    };

    /// A guest thread's call into a host function. The thread is suspended in the call: its
    /// stack holds the return address and then the stack arguments. After the function
    /// returns, bJIT returns to the caller as the calling convention requires, unless the
    /// function ended the thread.
    class CallFrame
    {
    public:
        /// Makes a frame for a host function that bJIT did not bind, which has no original to
        /// call.
        ///
        /// @param registers The thread's general purpose registers, in i386 encoding order,
        ///        which the frame reads and changes.
        /// @param thread The calling guest thread.
        /// @param convention How the caller passes the arguments.
        /// @param caller What runs guest code on the thread, or null where the frame cannot
        ///        call guest code.
        BJIT_API CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, Caller* caller = nullptr) noexcept;

        /// For bJIT: makes the frame of a host function bound at an address, one of the
        /// layers of those there.
        ///
        /// @param registers As for the other constructor.
        /// @param thread The calling guest thread.
        /// @param convention How the caller passes the arguments.
        /// @param caller What runs guest code on the thread, or null.
        /// @param function The guest address the host function is bound at.
        /// @param chain The host functions bound at @p function.
        /// @param layer The host function's place among them; 0 is the first bound.
        BJIT_API CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, Caller* caller, Address function, const void* chain, std::uint32_t layer) noexcept;

        /// Reads an argument as a 32-bit value. A 64-bit argument takes two consecutive
        /// indices, low half first.
        ///
        /// @param index The argument's index, counting from zero.
        /// @return The argument: from ECX or EDX for fastcall's first two, else from the
        ///         guest's stack.
        BJIT_API std::uint32_t GetArgument(std::uint32_t index) const noexcept;

        /// Sets the 32-bit result in EAX. Does nothing once the frame has ended.
        ///
        /// @param value The result.
        BJIT_API void SetResult(std::uint32_t value) noexcept;

        /// Sets the 64-bit result in EDX:EAX. Does nothing once the frame has ended.
        ///
        /// @param value The result.
        BJIT_API void SetResult64(std::uint64_t value) noexcept;

        /// @param reg The register.
        /// @return The register's value, which the function may change.
        BJIT_API std::uint32_t& GetRegister(Register reg) noexcept;

        /// @return The address the call returns to, at the top of the guest's stack.
        BJIT_API Address GetReturnAddress() const noexcept;

        /// @return The calling guest thread.
        ThreadID GetThread() const noexcept
        {
            return threadID;
        }

        /// @return How the caller passes the arguments.
        CallingConvention GetConvention() const noexcept
        {
            return callingConvention;
        }

        /// Calls a guest function on this thread, with arguments pushed as stdcall and cdecl
        /// expect, and returns when it returns. The function may call host functions in
        /// turn. The thread's registers are restored afterwards, except EAX and EDX, which
        /// are in the result.
        ///
        /// @param function The guest function's address.
        /// @param arguments Its stack arguments, first argument first.
        /// @return How the call ended, and EAX and EDX where it returned. Stopped where the
        ///         frame has no caller or has ended. A call that does not return ends the
        ///         frame.
        BJIT_API CallResult Call(Address function, std::span<const std::uint32_t> arguments);

        /// Runs what the host function stands in for, on the same frame: the host function
        /// hooked there before it, or else the guest's own code at the address, which sees
        /// the caller's return address, arguments and registers as they are now. Once it
        /// returns, the registers are as it left them, ESP as before the call, and EAX and
        /// EDX also in the result. A host function may call it any number of times.
        ///
        /// @return How the call ended, and EAX and EDX where it returned. Stopped where the
        ///         frame has no caller, has ended, or is not one bJIT made. A call that does
        ///         not return ends the frame.
        BJIT_API CallResult CallOriginal();

        /// @return The guest address the host function is bound at; 0 for a frame bJIT did
        ///         not make.
        Address GetFunction() const noexcept
        {
            return boundAt;
        }

        /// For bJIT.
        ///
        /// @return The host functions bound at GetFunction, or null.
        const void* GetChain() const noexcept
        {
            return boundChain;
        }

        /// For bJIT.
        ///
        /// @return This host function's place among those bound at GetFunction.
        std::uint32_t GetLayer() const noexcept
        {
            return boundLayer;
        }

        /// For bJIT: marks the frame as ended by a guest call that escaped or stopped.
        ///
        /// @param status How the guest call ended; Returned leaves the frame as it is.
        void MarkEnded(CallStatus status) noexcept
        {
            ended = ended || status != CallStatus::Returned;
        }

        /// @return Whether a guest call escaped or stopped, after which the frame no longer
        ///         describes the call: its results are not set, and bJIT does not return
        ///         to the caller through it.
        bool HasEnded() const noexcept
        {
            return ended;
        }

        /// Ends the calling thread instead of returning to the caller.
        void ExitThread() noexcept
        {
            exitsThread = true;
        }

        /// @return Whether the function ended the thread with ExitThread.
        bool IsExitingThread() const noexcept
        {
            return exitsThread;
        }

    private:
        std::span<std::uint32_t, 8> threadRegisters; ///< See GetRegister.
        Caller* guestCaller;                         ///< Runs Call and CallOriginal, or null.
        Address boundAt = 0;                         ///< See GetFunction.
        const void* boundChain = nullptr;            ///< See GetChain.
        std::uint32_t boundLayer = 0;                ///< See GetLayer.
        ThreadID threadID;                           ///< See GetThread.
        CallingConvention callingConvention;         ///< See GetConvention.
        bool exitsThread = false;                    ///< See IsExitingThread.
        bool ended = false;                          ///< See HasEnded.
    };

    /// A host function bound to a guest address. It runs on the calling guest thread's host
    /// thread, possibly on several threads at once.
    using HostFunction = MoveOnlyFunction<void(CallFrame&) const>;
}
