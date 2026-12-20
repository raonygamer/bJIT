#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <format>
#include <ucontext.h>

namespace bjit::execute
{
    namespace
    {
        /// The signals the handler takes: those a fault in translated code raises.
        constexpr std::array<int, 4> Signals = { SIGSEGV, SIGBUS, SIGILL, SIGFPE };

        /// How far below the stack pointer a write of translated code's own reaches: a call's
        /// return frame, or flags pushed.
        constexpr std::uintptr_t HostStackReach = 64;

#if !defined(__aarch64__)
        /// Where the stack pointer goes, below HostRSP, to drop the return frames: right above
        /// the sentinel's, which is 8 bytes. See execute::StubTable.
        constexpr std::uintptr_t SentinelFrame = 8;

        /// One of the interrupted code's general registers.
        ///
        /// The context keeps registers as greg_t, which is signed: they are converted, not
        /// read through a pointer of another type, which the aliasing rules forbid.
        ///
        /// @param machine The interrupted code's machine context.
        /// @param index The register's index in gregs, as REG_RIP.
        /// @return The register's value.
        std::uintptr_t GetRegister(const ucontext_t& machine, int index)
        {
            return static_cast<std::uintptr_t>(machine.uc_mcontext.gregs[index]);
        }

        /// Changes one of the interrupted code's general registers, which it resumes with.
        ///
        /// @param machine The interrupted code's machine context.
        /// @param index The register's index in gregs, as REG_RIP.
        /// @param value The register's new value.
        void SetRegister(ucontext_t& machine, int index, std::uintptr_t value)
        {
            machine.uc_mcontext.gregs[index] = static_cast<greg_t>(value);
        }

        /// The interrupted code's R15, which holds the thread's context in translated code.
        ///
        /// @param machine The interrupted code's machine context.
        /// @return R15's value.
        std::uintptr_t GetContextRegister(const ucontext_t& machine)
        {
            return static_cast<std::uintptr_t>(machine.uc_mcontext.gregs[REG_R15]);
        }

#endif

        /// The code cache whose translated code the installed handler handles faults in, or null
        /// when none is installed.
        const translate::CodeCache* Cache = nullptr;
        /// The stub a fault in translated code leaves through to the dispatcher.
        void* ExitStub = nullptr;
        /// The actions the handler replaced, one per signal in Signals.
        std::array<struct sigaction, Signals.size()> Previous{};

        /// The fault a signal stands for.
        ///
        /// @param signal The signal.
        /// @return IllegalInstruction for SIGILL, Arithmetic for SIGFPE, else AccessViolation.
        guest::FaultKind ToFaultKind(int signal)
        {
            switch (signal)
            {
            case SIGILL:
                return guest::FaultKind::IllegalInstruction;
            case SIGFPE:
                return guest::FaultKind::Arithmetic;
            default:
                return guest::FaultKind::AccessViolation;
            }
        }

        /// Handles a fault signal.
        ///
        /// A fault in translated code stops the guest with it and resumes at ExitStub, unless it is
        /// a write of translated code's own past the end of the host stack: then the return frames
        /// are dropped and the write is made again. A signal elsewhere goes back to the previous
        /// action, which takes it when the instruction runs again.
        ///
        /// @param signal The signal.
        /// @param info What raised it, with the faulting address.
        /// @param raw The interrupted code's `ucontext_t`.
        void HandleSignal(int signal, siginfo_t* info, void* raw)
        {
            ucontext_t& machine = *static_cast<ucontext_t*>(raw);
            if (Cache)
            {
#if defined(__aarch64__)
                auto& pc = machine.uc_mcontext.pc;
                auto& stack = machine.uc_mcontext.sp;
                const auto owner = machine.uc_mcontext.regs[19];
#else
                const auto pc = GetRegister(machine, REG_RIP);
                const auto stack = GetRegister(machine, REG_RSP);
                const auto owner = GetContextRegister(machine);
#endif
                if (const auto address = Cache->GetGuestAddressAt(pc))
                {
                    auto* context = reinterpret_cast<ThreadContext*>(owner);
                    // Return frames left by guest code that did not return ran out of host
                    // stack: they are dropped, down to the sentinel, and the write is made
                    // again. See execute::StubTable.
                    const auto written = reinterpret_cast<std::uintptr_t>(info->si_addr);
                    if (signal == SIGSEGV && written < stack && stack - written <= HostStackReach)
                    {
#if defined(__aarch64__)
                        // The retried spill saves X30. All its callers have been
                        // dropped, so its return must resume at the guest target
                        // through the dispatcher instead of a stale continuation.
                        stack = context->HostRSP;
                        machine.uc_mcontext.regs[30] = context->IndirectMiss;
#else
                        SetRegister(machine, REG_RSP, context->HostRSP - SentinelFrame);
#endif
                        return;
                    }
                    context->EIP = *address;
                    context->Stop = guest::StopReason::Fault;
                    context->Fault = ToFaultKind(signal);
                    context->FaultAddress = static_cast<guest::Address>(reinterpret_cast<std::uintptr_t>(info->si_addr));
#if defined(__aarch64__)
                    pc = reinterpret_cast<std::uintptr_t>(ExitStub);
#else
                    SetRegister(machine, REG_RIP, reinterpret_cast<std::uintptr_t>(ExitStub));
#endif
                    return;
                }
            }
            // Not translated code: hand the signal on as if bJIT were not there.
            for (std::size_t i = 0; i < Signals.size(); i++)
            {
                if (Signals[i] == signal)
                {
                    sigaction(signal, &Previous[i], nullptr);
                }
            }
        }
    }

    Result<FaultHandler> FaultHandler::Install(const translate::CodeCache& cache, void* exitStub)
    {
        if (Cache)
        {
            return Fail(ErrorCode::AlreadyLoaded, "a fault handler is already installed");
        }
        Cache = &cache;
        ExitStub = exitStub;
        struct sigaction action{};
        action.sa_sigaction = HandleSignal;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&action.sa_mask);
        for (std::size_t i = 0; i < Signals.size(); i++)
        {
            if (sigaction(Signals[i], &action, &Previous[i]) != 0)
            {
                const int error = errno;
                for (std::size_t j = 0; j < i; j++)
                {
                    sigaction(Signals[j], &Previous[j], nullptr);
                }
                Cache = nullptr;
                ExitStub = nullptr;
                return Fail(ErrorCode::OutOfMemory, std::format("cannot install the fault handler: {}", std::strerror(error)));
            }
        }
        FaultHandler handler;
        handler.installed = true;
        return handler;
    }

    void FaultHandler::Uninstall() noexcept
    {
        if (!installed)
        {
            return;
        }
        for (std::size_t i = 0; i < Signals.size(); i++)
        {
            sigaction(Signals[i], &Previous[i], nullptr);
        }
        Cache = nullptr;
        ExitStub = nullptr;
        installed = false;
    }
}
