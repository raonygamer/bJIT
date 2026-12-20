#pragma once

#include "execute/DebugPoint.hpp"

#include <bjit/guest/Execution.hpp>

#include <cstddef>
#include <cstdint>

namespace bjit::execute
{
    /// Work translated code leaves to the dispatcher, which does it and goes on at EIP.
    enum class ServiceRequest : std::uint32_t
    {
        None,                ///< Nothing to do.
        ReadTimeStampCounter ///< RDTSC: EDX:EAX becomes the guest's time-stamp counter.
    };

    /// The state of one guest thread while it is not running translated code. Translated code
    /// and the execution stubs address it through R15, so its layout is part of their ABI.
    struct ThreadContext
    {
        /// The general purpose registers, in i386 encoding order: EAX, ECX, EDX, EBX, ESP,
        /// EBP, ESI, EDI.
        std::uint32_t GPR[8];
        guest::Address EIP;       ///< Where the thread goes on.
        std::uint32_t EFLAGS;     ///< The guest's flags.
        std::uint32_t EFLAGSHigh; ///< Zero, so that EFLAGS loads as the quadword popfq expects.
        std::uint32_t MXCSR;      ///< The guest's MXCSR, which enter loads.
#if defined(__aarch64__)
        std::uint16_t FPUStatus;  ///< Comparison and TOP bits, packed below FPUControl in W25.
        std::uint16_t FPUControl; ///< The guest's x87 control word.
#else
        std::uint16_t FPUControl;     ///< The guest's x87 control word, which enter loads.
        std::uint16_t HostFPUControl; ///< The host's x87 control word, which exit gives back.
        std::uint32_t HostMXCSR;      ///< The host's MXCSR, which exit gives back.
#endif
        std::uint64_t HostRSP; ///< The host's RSP in enter's frame, which exit returns from.
        std::uint64_t Target;  ///< The translated code that the enter stub jumps to.
        /// The linkable jump the last exit left through, for the dispatcher to point at the
        /// block it went on to; zero when the exit was not a linkable one.
        std::uint64_t ExitLink;
        /// The indirect branch table translated code looks targets up in; see BlockLinker.
        std::uint64_t IndirectTable;
        /// The host code an indirect branch goes to when its target is not in IndirectTable.
        std::uint64_t IndirectMiss;
        guest::Address KPCR;         ///< The guest's FS base: this thread's KPCR.
        guest::StopReason Stop;      ///< Why translated code stopped the thread, or None.
        guest::Address FaultAddress; ///< The address a fault touched, for StopReason::Fault.
        guest::FaultKind Fault;      ///< The fault, for StopReason::Fault.
        ServiceRequest Service;      ///< Work left to the dispatcher, or None.
        /// An instruction hook's: the instruction after the hooked one.
        guest::Address HookNext;
        /// An instruction hook's: the host code translated code goes on at once the hooks
        /// return.
        std::uint64_t HookResume;
        /// The dispatcher running the thread, which runs its instruction hooks and bound host
        /// functions.
        void* Owner;
        /// Translated code's RSP while host code runs from a stub, which runs it below the
        /// return frames there.
        std::uint64_t ReturnStack;
        /// How far the return frames may grow: a stub that finds RSP below drops them, down
        /// to the enter stub's sentinel. See StubTable.
        std::uint64_t StackLimit;
        /// The guest's XMM0 to XMM7.
        alignas(16) std::uint8_t XMM[8][16];
#if defined(__aarch64__)
        /// Spill slots for the fixed D8-D15 return convention at host transitions only.
        alignas(16) double FP[8];
        /// MMX values in D16-D23 across a host call.
        std::uint64_t MM[8];
#else
        /// The x87 registers by their physical numbers, f80s as FXSAVE writes them: ST(i) is
        /// FPR[(FPUTop + i) % 8].
        alignas(16) std::uint8_t FPR[8][16];
        std::uint32_t FPUTop; ///< The x87 stack's TOP.
        /// The x87 status word's C0 to C3, in their places; TOP is FPUTop.
        std::uint16_t FPUStatus;
        /// Which x87 registers hold a value: bit i, physical register i, as FXSAVE's
        /// abridged tag byte has them.
        std::uint8_t FPUTags;
#endif
        DebugFlow Flow;                               ///< Control flow of the instruction at a debugger stop.
        const std::atomic<std::uint8_t>* DebugProbes; ///< Per-dispatcher checks, null in ordinary execution.

        /// @return The integer registers saved by the execution stub.
        guest::RegisterState GetRegisters() const noexcept
        {
            return guest::RegisterState{
                .EAX = GPR[0],
                .ECX = GPR[1],
                .EDX = GPR[2],
                .EBX = GPR[3],
                .ESP = GPR[4],
                .EBP = GPR[5],
                .ESI = GPR[6],
                .EDI = GPR[7],
                .EIP = EIP,
                .EFLAGS = EFLAGS,
            };
        }
    };

    static_assert(offsetof(ThreadContext, EIP) == 0x20);
    static_assert(offsetof(ThreadContext, EFLAGS) == 0x24);
    static_assert(offsetof(ThreadContext, XMM) % 16 == 0);
    static_assert(offsetof(ThreadContext, ExitLink) % 8 == 0);
#if !defined(__aarch64__)
    static_assert(offsetof(ThreadContext, FPR) % 16 == 0);
#endif
}
