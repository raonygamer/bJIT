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

namespace bjit
{
    namespace
    {
        constexpr std::array<int, 4> s_Signals = { SIGSEGV, SIGBUS, SIGILL, SIGFPE };

        // How far below RSP a write of translated code's own reaches: a call's return frame,
        // or flags pushed.
        constexpr std::uintptr_t HostStackReach = 64;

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
            auto* machine = static_cast<ucontext_t*>(raw);
            greg_t* registers = machine->uc_mcontext.gregs;
            const auto pc = static_cast<std::uintptr_t>(registers[REG_RIP]);
            if (s_Cache)
            {
                if (const auto address = s_Cache->titleAddressAt(pc))
                {
                    auto* context = reinterpret_cast<ThreadContext*>(registers[REG_R15]);
                    // Return frames left by title code that did not return ran out of host
                    // stack: they are dropped, down to the sentinel, and the write is made
                    // again. See ExecutionStubs.
                    const auto stackPointer = static_cast<std::uintptr_t>(registers[REG_RSP]);
                    const auto written = reinterpret_cast<std::uintptr_t>(info->si_addr);
                    if (signal == SIGSEGV && written < stackPointer && stackPointer - written <= HostStackReach)
                    {
                        registers[REG_RSP] = static_cast<greg_t>(context->HostRSP - 8);
                        return;
                    }
                    context->EIP = *address;
                    context->Stop = StopReason::Fault;
                    context->Fault = faultKind(signal);
                    context->FaultAddress = static_cast<Address>(reinterpret_cast<std::uintptr_t>(info->si_addr));
                    registers[REG_RIP] = static_cast<greg_t>(reinterpret_cast<std::uintptr_t>(s_ExitStub));
                    return;
                }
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
