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
        // sentinel's, which is 8 bytes on x86-64 and 16 on A64. See ExecutionStubTable.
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
#endif

#if defined(__aarch64__)
        void emptyX87(ucontext_t&)
        {
        }
#else
        // TOP, in the x87 status word.
        constexpr std::uint16_t X87Top = 0x3800;

        // Lowered code keeps values of its own on the host's x87, nothing of the title's:
        // emptied for the code after.
        void emptyX87(ucontext_t& machine)
        {
            if (executionMode() == ExecutionMode::Lowered && machine.uc_mcontext.fpregs)
            {
                machine.uc_mcontext.fpregs->ftw = 0;
                machine.uc_mcontext.fpregs->swd &= static_cast<std::uint16_t>(~X87Top);
            }
        }
#endif

        const CodeCache* s_Cache = nullptr;
        void* s_ExitStub = nullptr;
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
            if (s_Cache)
            {
                if (const auto address = s_Cache->titleAddressAt(programCounter(machine)))
                {
                    auto* context = reinterpret_cast<ThreadContext*>(contextRegister(machine));
                    // Return frames left by title code that did not return ran out of host
                    // stack: they are dropped, down to the sentinel, and the write is made
                    // again. See ExecutionStubTable.
                    const std::uintptr_t stack = stackPointer(machine);
                    const auto written = reinterpret_cast<std::uintptr_t>(info->si_addr);
                    if (signal == SIGSEGV && written < stack && stack - written <= HostStackReach)
                    {
                        stackPointer(machine) = context->HostRSP - SentinelFrame;
                        return;
                    }
                    context->EIP = *address;
                    context->Stop = StopReason::Fault;
                    context->Fault = faultKind(signal);
                    context->FaultAddress = static_cast<Address>(reinterpret_cast<std::uintptr_t>(info->si_addr));
                    programCounter(machine) = reinterpret_cast<std::uintptr_t>(s_ExitStub);
                    emptyX87(machine);
                    return;
                }
            }
            // The interpreter's access to title memory: back to where it was armed. The signal
            // is not blocked in the handler (SA_NODEFER), so leaving it by longjmp leaves the
            // mask as it was.
            FaultRecovery* recovery = FaultRecovery::current();
            const auto faulted = reinterpret_cast<std::uintptr_t>(info->si_addr);
            if (recovery && recovery->Armed && (signal == SIGSEGV || signal == SIGBUS) && faulted - TitleSpace::base() <= UINT32_MAX)
            {
                recovery->Armed = false;
                recovery->Kind = FaultKind::AccessViolation;
                recovery->FaultAddress = static_cast<Address>(faulted - TitleSpace::base());
                std::longjmp(recovery->Point, 1);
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

    Result<FaultHandler> FaultHandler::install(const CodeCache& cache, void* exitStub)
    {
        if (s_Cache)
        {
            return fail(ErrorCode::AlreadyLoaded, "a fault handler is already installed");
        }
        s_Cache = &cache;
        s_ExitStub = exitStub;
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
        m_Installed = false;
    }
}
