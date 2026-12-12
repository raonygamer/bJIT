#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <functional>
#include <string>

namespace bjit
{
    // Identifies a guest thread for as long as bJIT runs it. IDs are not reused.
    using ThreadID = std::uint32_t;

    // Returning to this address ends the thread. It lies in the Xbox flash ROM window,
    // which guests never execute, so a start routine may be given it as its return address.
    constexpr guest::Address ThreadExitAddress = 0xFFFFFFF0;

    // The rate of the guest's time-stamp counter, which RDTSC reads: the Xbox CPU's
    // 733.33 MHz clock, kept from the host's steady clock whatever the host CPU runs at.
    constexpr std::uint64_t TimeStampFrequency = 733'333'333;

    enum class StopReason : std::uint32_t
    {
        None,
        // Guest code raised an exception, as the CPU would; FaultKind says which.
        Fault,
        // The instruction at EIP has no translation yet.
        UnsupportedInstruction,
        UndecodableInstruction,
        // Control reached a kernel export that nothing is bound to.
        KernelCall,
        // Control reached an address outside the guest's loaded code.
        InvalidTarget,
        // The thread returned to ThreadExitAddress, or a host function ended it.
        ThreadExit,
        // The thread ended because a stop was requested.
        Terminated
    };

    enum class FaultKind : std::uint32_t
    {
        AccessViolation,
        IllegalInstruction,
        Arithmetic
    };

    // The guest's registers at the point execution stopped.
    struct RegisterState
    {
        std::uint32_t EAX;
        std::uint32_t ECX;
        std::uint32_t EDX;
        std::uint32_t EBX;
        std::uint32_t ESP;
        std::uint32_t EBP;
        std::uint32_t ESI;
        std::uint32_t EDI;
        guest::Address EIP;
        std::uint32_t EFLAGS;
    };

    struct StopInfo
    {
        StopReason Reason;
        ThreadID Thread;
        RegisterState Registers;
        FaultKind Fault;
        // The address an access violation touched.
        guest::Address FaultAddress;
        std::uint32_t KernelOrdinal;
        // The instruction at EIP, disassembled, when it is readable.
        std::string Instruction;
    };

    // Where a new guest thread starts. The caller owns the stack and the memory FS points
    // at, and lays out whatever the start routine expects on its stack, including the
    // return address.
    struct ThreadStart
    {
        guest::Address EntryPoint;
        guest::Address StackPointer;
        // The thread's FS base, at which guests expect the kernel's KPCR.
        guest::Address FSBase;
    };

    // Notifications from running guest threads. Each is called on the thread it concerns,
    // or on the thread that requested the stop, and must not block on other guest threads.
    struct ExecutionCallbacks
    {
        // A stop was requested, by the host or because a thread stopped abnormally. Host
        // functions that block, such as kernel waits, must return when this is called.
        std::function<void()> StopRequested;
        // A thread ended, for any reason.
        std::function<void(const StopInfo&)> ThreadStopped;
        // A host thread that is no guest thread calls guest code for the first time, with the
        // guest thread ID it is given: lays out its stack and FS base as for a thread that is
        // started, without a start routine. Without it, bJIT lays out a standalone stack and
        // control region.
        std::function<Result<ThreadStart>(ThreadID)> ThreadAttached;
        // The attached thread exited, or the guest::Machine is destroyed.
        std::function<void(ThreadID)> ThreadDetached;
    };
}
