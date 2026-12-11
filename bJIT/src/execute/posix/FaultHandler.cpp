#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Execution.hpp>

#include <array>
#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <format>
#include <ucontext.h>

namespace bjit
{
    namespace
    {
        constexpr std::array<int, 4> s_Signals = { SIGSEGV, SIGBUS, SIGILL, SIGFPE };

        // How far below the stack pointer a write of translated code's own reaches: a call's
        // return frame, or flags pushed.
        constexpr std::uintptr_t HostStackReach = 64;

        // The registers of the interrupted code that the handler reads and changes, and
        // where the stack pointer goes to drop the return frames: right above the
        // sentinel's, which is 8 bytes on amd64 and 16 on aarch64. See ExecutionStubTable.
#if defined(__aarch64__)
        constexpr std::uintptr_t SentinelFrame = 16;

        std::uintptr_t& programCounter(ucontext_t& machine)
        {
            return reinterpret_cast<std::uintptr_t&>(machine.uc_mcontext.pc);
        }

        std::uintptr_t& stackPointer(ucontext_t& machine)
        {
            return reinterpret_cast<std::uintptr_t&>(machine.uc_mcontext.sp);
        }

        // X27.
        std::uintptr_t contextRegister(const ucontext_t& machine)
        {
            return static_cast<std::uintptr_t>(machine.uc_mcontext.regs[27]);
        }

        // X0, a function's first argument.
        std::uintptr_t& argumentRegister(ucontext_t& machine)
        {
            return reinterpret_cast<std::uintptr_t&>(machine.uc_mcontext.regs[0]);
        }

        // aarch64 has no direction flag.
        void clearDirection(ucontext_t&)
        {
        }

        // Where a function the handler resumes in starts: aligned, as a call leaves it.
        constexpr std::uintptr_t CallAlignment = 0;
#else
        constexpr std::uintptr_t SentinelFrame = 8;

        std::uintptr_t& programCounter(ucontext_t& machine)
        {
            return reinterpret_cast<std::uintptr_t&>(machine.uc_mcontext.gregs[REG_RIP]);
        }

        std::uintptr_t& stackPointer(ucontext_t& machine)
        {
            return reinterpret_cast<std::uintptr_t&>(machine.uc_mcontext.gregs[REG_RSP]);
        }

        // R15.
        std::uintptr_t contextRegister(const ucontext_t& machine)
        {
            return static_cast<std::uintptr_t>(machine.uc_mcontext.gregs[REG_R15]);
        }

        // RDI, a function's first argument.
        std::uintptr_t& argumentRegister(ucontext_t& machine)
        {
            return reinterpret_cast<std::uintptr_t&>(machine.uc_mcontext.gregs[REG_RDI]);
        }

        // The direction flag, which a lowered block's REP MOVS or REP STOS sets to go
        // downward, cleared: the block's landing and what it calls have it clear.
        void clearDirection(ucontext_t& machine)
        {
            constexpr greg_t Direction = 0x400;
            machine.uc_mcontext.gregs[REG_EFL] &= ~Direction;
        }

        // Where a function the handler resumes in starts: 8 below a 16-byte boundary, as a
        // call's return frame leaves it.
        constexpr std::uintptr_t CallAlignment = 8;
#endif

        // The stack a function that the handler resumes in is entered with, below at:
        // past the interrupted code's red zone, with room for what it calls.
        constexpr std::uintptr_t ResumeFrame = 256;

        std::uintptr_t resumeStack(std::uintptr_t at) noexcept
        {
            return ((at - ResumeFrame) & ~std::uintptr_t{ 15 }) - CallAlignment;
        }

        // Back to where the recovery was armed, from the thread itself, past the signal's
        // delivery: the signal's return has put back the floating-point state the
        // interrupted code had, the guest's x87 stack among it where that was in the
        // host's, which leaving the handler by longjmp would not.
        [[noreturn]] void jumpBack(FaultRecovery* recovery)
        {
            std::longjmp(recovery->Point, 1);
        }

        const CodeCache* s_Cache = nullptr;
        void* s_ExitStub = nullptr;
        void* s_ExitStatusStub = nullptr;

        // Where a fault at site goes on, the stop recorded.
        std::uintptr_t resumeAt(const FaultSite& site)
        {
            switch (site.How)
            {
            case FaultSite::Resume::Landing:
                return site.Landing;
            case FaultSite::Resume::ExitStatus:
                return reinterpret_cast<std::uintptr_t>(s_ExitStatusStub);
            default:
                return reinterpret_cast<std::uintptr_t>(s_ExitStub);
            }
        }
        std::array<struct sigaction, s_Signals.size()> s_Previous{};

        FaultKind faultKind(int signal)
        {
            switch (signal)
            {
            case SIGILL:
                return FaultKind::IllegalInstruction;
            case SIGFPE:
                return FaultKind::Arithmetic;
            default:
                return FaultKind::AccessViolation;
            }
        }

        void handleSignal(int signal, siginfo_t* info, void* raw)
        {
            ucontext_t& machine = *static_cast<ucontext_t*>(raw);
            const std::optional<FaultSite> site = s_Cache ? s_Cache->faultSiteAt(programCounter(machine)) : std::nullopt;
            const std::uintptr_t stack = stackPointer(machine);
            const auto written = reinterpret_cast<std::uintptr_t>(info->si_addr);
            // At a probe, a read of a frame's pages or a write below RSP by code that keeps
            // nothing on the stack, the stack ran out: any other fault there is not
            // translated code's to resume, as where it has no site.
            const bool probed = site && site->How == FaultSite::Resume::Unwind;
            if (site && site->How != FaultSite::Resume::Nowhere && (!probed || (signal == SIGSEGV && written < stack)))
            {
                auto* context = reinterpret_cast<ThreadContext*>(contextRegister(machine));
                // Return frames left by guest code that did not return ran out of host
                // stack: they are dropped, down to the sentinel, and the write is made
                // again. See ExecutionStubTable. Lowered code reads the stack first where
                // its frames go, and reads it again so; code without one writes again.
                if (site->How == FaultSite::Resume::ExitStub && signal == SIGSEGV && written < stack && stack - written <= HostStackReach)
                {
                    stackPointer(machine) = context->HostRSP - SentinelFrame;
                    return;
                }
                if (probed)
                {
                    stackPointer(machine) = context->HostRSP - SentinelFrame - site->Below;
                    return;
                }
                // Directly translated code leaves by the exit stub, which stores the
                // guest's registers; a lowered block's access by its landing, the guest's
                // state where the block has it there.
                context->EIP = site->Instruction;
                context->Stop = StopReason::Fault;
                context->Fault = faultKind(signal);
                context->FaultAddress = static_cast<Address>(reinterpret_cast<std::uintptr_t>(info->si_addr));
                if (site->How == FaultSite::Resume::Landing)
                {
                    clearDirection(machine);
                }
                programCounter(machine) = resumeAt(*site);
                return;
            }
            // The interpreter's access to guest memory, or that of a handler lowered code
            // called: back to where it was armed. Not from lowered code, whose own accesses
            // have their landings.
            FaultRecovery* recovery = FaultRecovery::current();
            const auto faulted = reinterpret_cast<std::uintptr_t>(info->si_addr);
            if (!site && recovery && recovery->Armed && (signal == SIGSEGV || signal == SIGBUS) && faulted - GuestSpace::base() <= UINT32_MAX)
            {
                recovery->Armed = false;
                recovery->Kind = FaultKind::AccessViolation;
                recovery->FaultAddress = static_cast<Address>(faulted - GuestSpace::base());
                argumentRegister(machine) = reinterpret_cast<std::uintptr_t>(recovery);
                stackPointer(machine) = resumeStack(stackPointer(machine));
                programCounter(machine) = reinterpret_cast<std::uintptr_t>(&jumpBack);
                return;
            }
            // Not translated code: hand the signal on as if bJIT were not there.
            for (std::size_t i = 0; i < s_Signals.size(); i++)
            {
                if (s_Signals[i] == signal)
                {
                    sigaction(signal, &s_Previous[i], nullptr);
                }
            }
        }
    }

    Result<FaultHandler> FaultHandler::install(const CodeCache& cache, void* exitStub, void* exitStatusStub)
    {
        if (s_Cache)
        {
            return fail(ErrorCode::AlreadyLoaded, "a fault handler is already installed");
        }
        s_Cache = &cache;
        s_ExitStub = exitStub;
        s_ExitStatusStub = exitStatusStub;
        struct sigaction action{};
        action.sa_sigaction = handleSignal;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&action.sa_mask);
        for (std::size_t i = 0; i < s_Signals.size(); i++)
        {
            if (sigaction(s_Signals[i], &action, &s_Previous[i]) != 0)
            {
                const int error = errno;
                for (std::size_t j = 0; j < i; j++)
                {
                    sigaction(s_Signals[j], &s_Previous[j], nullptr);
                }
                s_Cache = nullptr;
                s_ExitStub = nullptr;
                s_ExitStatusStub = nullptr;
                return fail(ErrorCode::OutOfMemory, std::format("cannot install the fault handler: {}", std::strerror(error)));
            }
        }
        FaultHandler handler;
        handler.m_Installed = true;
        return handler;
    }

    void FaultHandler::uninstall() noexcept
    {
        if (!m_Installed)
        {
            return;
        }
        for (std::size_t i = 0; i < s_Signals.size(); i++)
        {
            sigaction(s_Signals[i], &s_Previous[i], nullptr);
        }
        s_Cache = nullptr;
        s_ExitStub = nullptr;
        s_ExitStatusStub = nullptr;
        m_Installed = false;
    }
}
