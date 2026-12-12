#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <functional>
#include <string>

namespace bjit::guest
{
    /// One of the guest's SSE registers, in the lanes it may be read as.
    union XMMRegister
    {
        std::uint8_t U8[16];  ///< As 16 bytes.
        std::uint32_t U32[4]; ///< As four 32-bit integers.
        std::uint64_t U64[2]; ///< As two 64-bit integers.
        float F32[4];         ///< As four single-precision floats.
        double F64[2];        ///< As two double-precision floats.
    };

    static_assert(sizeof(XMMRegister) == 16);

    /// Identifies a guest thread for as long as bJIT runs it. IDs are not reused.
    using ThreadID = std::uint32_t;

    /// Returning to this address ends the thread. It lies in the Xbox flash ROM window,
    /// which guests never execute, so a start routine may be given it as its return address.
    constexpr Address ThreadExitAddress = 0xFFFFFFF0;

    /// The rate of the guest's time-stamp counter, which RDTSC reads: the Xbox CPU's
    /// 733.33 MHz clock, kept from the host's steady clock whatever the host CPU runs at.
    constexpr std::uint64_t TimeStampFrequency = 733'333'333;

    /// Why a guest thread stopped.
    enum class StopReason : std::uint32_t
    {
        None,                   ///< It has not stopped.
        Fault,                  ///< Guest code raised an exception, as the CPU would; FaultKind says which.
        UnsupportedInstruction, ///< The instruction at EIP has no translation yet.
        UndecodableInstruction, ///< The bytes at EIP do not decode as an instruction.
        KernelCall,             ///< Control reached a kernel export that nothing is bound to.
        InvalidTarget,          ///< Control reached an address outside the guest's loaded code.
        ThreadExit,             ///< The thread returned to ThreadExitAddress, or a host function ended it.
        Terminated              ///< The thread ended because a stop was requested.
    };

    /// Which exception guest code raised, for StopReason::Fault.
    enum class FaultKind : std::uint32_t
    {
        AccessViolation,    ///< A memory access the guest may not make.
        IllegalInstruction, ///< An instruction the processor does not run.
        Arithmetic          ///< An arithmetic exception, such as an integer division by zero.
    };

    /// The guest's registers at the point execution stopped.
    struct RegisterState
    {
        std::uint32_t EAX;    ///< EAX.
        std::uint32_t ECX;    ///< ECX.
        std::uint32_t EDX;    ///< EDX.
        std::uint32_t EBX;    ///< EBX.
        std::uint32_t ESP;    ///< ESP.
        std::uint32_t EBP;    ///< EBP.
        std::uint32_t ESI;    ///< ESI.
        std::uint32_t EDI;    ///< EDI.
        Address EIP;          ///< The instruction it stopped at.
        std::uint32_t EFLAGS; ///< EFLAGS.
    };

    /// How and where a guest thread stopped.
    struct StopInfo
    {
        StopReason Reason;           ///< Why it stopped.
        ThreadID Thread;             ///< The thread that stopped.
        RegisterState Registers;     ///< Its registers when it stopped.
        FaultKind Fault;             ///< The exception, for StopReason::Fault.
        Address FaultAddress;        ///< The address an access violation touched.
        std::uint32_t KernelOrdinal; ///< The export's ordinal, for StopReason::KernelCall.
        std::string Instruction;     ///< The instruction at EIP, disassembled, when it is readable.
    };

    /// Where a new guest thread starts. The caller owns the stack and the memory FS points
    /// at, and lays out whatever the start routine expects on its stack, including the
    /// return address.
    struct ThreadStart
    {
        Address EntryPoint;   ///< The start routine.
        Address StackPointer; ///< ESP at the start.
        Address FSBase;       ///< The thread's FS base, at which guests expect the kernel's KPCR.
    };

    /// Notifications from running guest threads. Each is called on the thread it concerns,
    /// or on the thread that requested the stop, and must not block on other guest threads.
    struct ExecutionCallbacks
    {
        /// A stop was requested, by the host or because a thread stopped abnormally. Host
        /// functions that block, such as kernel waits, must return when this is called.
        std::function<void()> StopRequested;
        /// A thread ended, for any reason, with how it stopped.
        std::function<void(const StopInfo&)> ThreadStopped;
        /// A host thread that is no guest thread calls guest code for the first time, with the
        /// guest thread ID it is given: lays out its stack and FS base as for a thread that is
        /// started, without a start routine, and returns them, or an error that fails the
        /// call. Without it, bJIT lays out a standalone stack and control region.
        std::function<Result<ThreadStart>(ThreadID)> ThreadAttached;
        /// The attached thread with the ID exited, or the Machine is destroyed.
        std::function<void(ThreadID)> ThreadDetached;
    };
}
