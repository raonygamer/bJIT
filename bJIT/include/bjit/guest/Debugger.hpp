#pragma once

#include <bjit/Export.hpp>
#include <bjit/guest/Execution.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <memory>
#include <optional>
#include <vector>

namespace bjit::execute
{
    class Dispatcher;
    struct ThreadContext;
}

namespace bjit::guest
{
    /// What the debugger is waiting for on a guest thread.
    enum class DebugStatus : std::uint8_t
    {
        Running,  ///< No outstanding command.
        Pausing,  ///< Waiting for an instruction boundary.
        Paused,   ///< Stopped before executing an instruction.
        Stepping, ///< Running to the target of a step.
        Paced     ///< Running at a limited instruction rate.
    };

    /// Why the debugger parked a thread.
    enum class DebugReason : std::uint8_t
    {
        Pause,      ///< Explicit pause, including a pause on startup.
        Breakpoint, ///< Matching guest instruction address.
        Step        ///< The previous step finished.
    };

    /// The extent of one forward step.
    enum class StepKind : std::uint8_t
    {
        Into, ///< One guest instruction.
        Over, ///< For a call, run to its return address in the same frame.
        Out   ///< Run through the current frame's return.
    };

    /// Breakpoint scope shared by every controller attached to this debugger.
    struct DebugBreakpoint
    {
        Address Location; ///< Guest instruction address.
        ThreadID Thread;  ///< Zero for every guest thread.

        /// Orders breakpoints by address, then by thread.
        /// @param other Scope to compare.
        /// @return Ordering of the two keys.
        auto operator<=>(const DebugBreakpoint& other) const = default;
    };

    /// One guest thread known to the debugger.
    struct DebugThread
    {
        ThreadID ID;            ///< Guest thread ID.
        Address Binding;        ///< Current host-bound guest address, zero in translated code.
        DebugStatus Status;     ///< Debugger state, independent of kernel waits.
        std::uint64_t Sequence; ///< Last stop number on this thread, initially zero.
    };

    /// A copy taken on the guest thread before the instruction at Registers.EIP.
    struct DebugSnapshot
    {
        ThreadID Thread;                                ///< Guest thread ID.
        std::uint64_t Sequence;                         ///< Increases at each stop.
        DebugReason Reason;                             ///< What stopped execution.
        RegisterState Registers;                        ///< Original i386 registers and flags.
        Address Next;                                   ///< Fallthrough address, including for taken branches.
        std::uintptr_t HostResume;                      ///< Native code that will resume the translation.
        std::array<XMMRegister, 8> XMM;                 ///< SSE registers.
        std::uint32_t MXCSR;                            ///< SSE status and control.
        std::uint16_t FPUControl;                       ///< x87 control word.
        std::uint16_t FPUStatus;                        ///< x87 status word including TOP.
        std::uint8_t FPUTags;                           ///< Nonempty physical registers in FXSAVE order.
        std::array<std::array<std::uint8_t, 10>, 8> ST; ///< Logical ST(0) through ST(7), including MMX payloads.
    };

    /// Cooperative debugger owned by one Machine. Commands may come from another host thread.
    ///
    /// @note No command suspends a thread inside host code. A pause is acknowledged only when
    ///       the thread reaches a translated instruction. Consume snapshots by value.
    class Debugger
    {
    public:
        /// Releases the debugger after the machine's threads have finished.
        BJIT_API ~Debugger();
        Debugger(const Debugger&) = delete;
        Debugger& operator=(const Debugger&) = delete;

        /// Ends this session and releases all stops, including on attached host threads.
        ///
        /// @note Call before tearing down host services that may still call guest code. No later
        ///       command can park a thread on this machine.
        BJIT_API void Close();

        /// @return Owned snapshot of all breakpoints in address and thread order.
        BJIT_API std::vector<DebugBreakpoint> GetBreakpoints() const;
        /// @return Guest threads in ID order, including pending pauses.
        BJIT_API std::vector<DebugThread> GetThreads() const;
        /// @param id Guest thread ID.
        /// @return A copy of the current stop, or nothing unless the thread is parked.
        BJIT_API std::optional<DebugSnapshot> GetSnapshot(ThreadID id) const;
        /// Waits for a new stop without relying on guest frame callbacks.
        ///
        /// @param id Guest thread ID, or zero for any thread.
        /// @param after Ignore stops up to and including this sequence number.
        /// @param timeout Maximum time to wait.
        /// @return A matching snapshot, or nothing after timeout, thread exit or shutdown.
        BJIT_API std::optional<DebugSnapshot> Wait(ThreadID id, std::uint64_t after, std::chrono::milliseconds timeout) const;
        /// Requests an instruction-boundary stop.
        ///
        /// @param id Guest thread, or zero for all current and newly arriving threads.
        /// @return False for an unknown thread.
        BJIT_API bool Pause(ThreadID id = 0);
        /// Releases debugger stops, stepping and pacing without changing kernel suspension.
        ///
        /// @param id Guest thread, or zero for all threads.
        /// @return False for an unknown thread.
        BJIT_API bool Resume(ThreadID id = 0);
        /// Advances a stopped thread until the requested boundary or an intervening breakpoint.
        ///
        /// @param id Parked guest thread.
        /// @param kind How far to advance.
        /// @return False unless the thread was parked.
        BJIT_API bool Step(ThreadID id, StepKind kind = StepKind::Into);
        /// Limits a thread's rate using interruptible monotonic deadlines.
        ///
        /// @param id Guest thread ID.
        /// @param instructionsPerSecond Requested rate, from one to one billion.
        /// @return False for an invalid rate or unknown thread.
        BJIT_API bool Pace(ThreadID id, std::uint32_t instructionsPerSecond);
        /// Adds a breakpoint on an original guest instruction.
        ///
        /// @param address Guest instruction address.
        /// @param id Restrict to this guest thread, or zero for any.
        /// @return True for a newly added breakpoint.
        BJIT_API bool AddBreakpoint(Address address, ThreadID id = 0);
        /// Removes a breakpoint without changing the state of a parked thread.
        ///
        /// @param address Guest instruction address.
        /// @param id Thread restriction used when adding the breakpoint.
        /// @return True if removed.
        BJIT_API bool RemoveBreakpoint(Address address, ThreadID id = 0);

    private:
        friend class Machine;
        friend class execute::Dispatcher;
        /// Binds the stop signal that interrupts all waits.
        ///
        /// @param stop Machine shutdown request.
        explicit Debugger(const std::atomic<bool>& stop);
        /// @param id New dispatcher ID.
        /// @param binding Address of the current host call, observed until Detach.
        /// @return The thread's fast probe table, valid until Detach.
        const std::atomic<std::uint8_t>* Attach(ThreadID id, const std::atomic<Address>& binding);
        /// @param id Dispatcher that has finished.
        void Detach(ThreadID id);
        /// @param id Guest thread ID.
        /// @param context Live state in the instruction stub.
        /// @return False if the thread must leave translated code for shutdown.
        bool Check(ThreadID id, const execute::ThreadContext& context);
        /// Wakes parked threads when stop has been requested.
        void Wake();

        struct State;
        std::unique_ptr<State> state; ///< Synchronization, breakpoints and registered threads.
    };
}
