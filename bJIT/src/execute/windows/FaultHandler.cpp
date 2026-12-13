#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <cstdint>
#include <malloc.h>
#include <memory>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit::execute
{
    namespace
    {
        /// The code cache whose translated code the installed handler handles faults in, or null
        /// when none is installed.
        const translate::CodeCache* Cache = nullptr;
        /// The stub a fault in translated code leaves through to the dispatcher.
        void* ExitStub = nullptr;
        /// The vectored exception handler's registration, or null.
        void* Handle = nullptr;

        /// The fault an exception code stands for.
        ///
        /// @param code The exception code.
        /// @param kind Receives the fault where there is one.
        /// @return True where the code is a fault of translated code's, false for any other.
        bool ToFaultKind(DWORD code, guest::FaultKind& kind)
        {
            switch (code)
            {
            case EXCEPTION_ACCESS_VIOLATION:
            case EXCEPTION_IN_PAGE_ERROR:
            case EXCEPTION_DATATYPE_MISALIGNMENT:
                kind = guest::FaultKind::AccessViolation;
                return true;
            case EXCEPTION_ILLEGAL_INSTRUCTION:
            case EXCEPTION_PRIV_INSTRUCTION:
                kind = guest::FaultKind::IllegalInstruction;
                return true;
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
            case EXCEPTION_INT_OVERFLOW:
                kind = guest::FaultKind::Arithmetic;
                return true;
            default:
                return false;
            }
        }

        /// Restores the guard page after leaving the exhausted stack, then retries the
        /// interrupted instruction. Without a guard, a second overflow kills the process.
        ///
        /// @param interrupted The translated registers with the call stack unwound.
        /// @param address The guest instruction to report if the guard cannot be restored.
        [[noreturn]] void ResumeAfterOverflow(CONTEXT* interrupted, guest::Address address)
        {
            if (!_resetstkoflw())
            {
                auto* context = reinterpret_cast<ThreadContext*>(interrupted->R15);
                context->EIP = address;
                context->Stop = guest::StopReason::Fault;
                context->Fault = guest::FaultKind::AccessViolation;
                context->FaultAddress = 0;
                interrupted->Rip = reinterpret_cast<DWORD64>(ExitStub);
            }
            RtlRestoreContext(interrupted, nullptr);
            std::unreachable();
        }

        /// Drops abandoned host return frames down to the sentinel. The CRT must restore
        /// the stack guard after exception dispatch, so keep the interrupted registers
        /// in the vacated space and enter ResumeAfterOverflow with a Windows x64 frame.
        ///
        /// @param registers The registers Windows resumes with.
        /// @param address The interrupted guest instruction.
        void DropReturnFrames(CONTEXT& registers, guest::Address address)
        {
            constexpr DWORD64 ReturnSlot = sizeof(DWORD64);
            constexpr DWORD64 ShadowSpace = 4 * sizeof(DWORD64);
            constexpr DWORD DirectionFlag = 1 << 10;
            const auto* context = reinterpret_cast<ThreadContext*>(registers.R15);
            const DWORD64 sentinel = context->HostRSP - ReturnSlot;
            const DWORD64 saved = (sentinel - sizeof(CONTEXT)) & ~(alignof(CONTEXT) - 1);
            auto* interrupted = std::construct_at(reinterpret_cast<CONTEXT*>(saved), registers);
            interrupted->ContextFlags = CONTEXT_FULL;
            interrupted->Rsp = sentinel;
            registers.Rsp = saved - ShadowSpace - ReturnSlot;
            registers.Rip = reinterpret_cast<DWORD64>(&ResumeAfterOverflow);
            registers.Rcx = saved;
            registers.Rdx = address;
            registers.EFlags &= ~DirectionFlag;
        }

        /// Handles an exception, as a vectored exception handler.
        ///
        /// A fault in translated code stops the guest with it and resumes at ExitStub. A stack
        /// overflow in translated code drops the return frames and makes the write again.
        ///
        /// @param exception The exception and the interrupted code's registers.
        /// @return EXCEPTION_CONTINUE_EXECUTION where it handled the exception, else
        ///         EXCEPTION_CONTINUE_SEARCH, to hand it on.
        LONG CALLBACK HandleException(EXCEPTION_POINTERS* exception)
        {
            const DWORD code = exception->ExceptionRecord->ExceptionCode;
            guest::FaultKind kind;
            if (!Cache || (code != EXCEPTION_STACK_OVERFLOW && !ToFaultKind(code, kind)))
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            CONTEXT* registers = exception->ContextRecord;
            const auto address = Cache->GetGuestAddressAt(static_cast<std::uintptr_t>(registers->Rip));
            if (!address)
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            if (code == EXCEPTION_STACK_OVERFLOW)
            {
                DropReturnFrames(*registers, *address);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            auto* context = reinterpret_cast<ThreadContext*>(registers->R15);
            context->EIP = *address;
            context->Stop = guest::StopReason::Fault;
            context->Fault = kind;
            context->FaultAddress = 0;
            if (kind == guest::FaultKind::AccessViolation && exception->ExceptionRecord->NumberParameters >= 2)
            {
                context->FaultAddress = static_cast<guest::Address>(exception->ExceptionRecord->ExceptionInformation[1]);
            }
            registers->Rip = reinterpret_cast<DWORD64>(ExitStub);
            return EXCEPTION_CONTINUE_EXECUTION;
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
        Handle = AddVectoredExceptionHandler(1, HandleException);
        if (!Handle)
        {
            Cache = nullptr;
            return Fail(ErrorCode::OutOfMemory, "cannot install the fault handler");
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
        RemoveVectoredExceptionHandler(Handle);
        Handle = nullptr;
        Cache = nullptr;
        ExitStub = nullptr;
        installed = false;
    }
}
