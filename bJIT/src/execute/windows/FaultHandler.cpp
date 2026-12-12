#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <cstdint>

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
            // Return frames left by guest code that did not return ran out of host stack:
            // they are dropped, down to the sentinel, and the write is made again. See
            // execute::StubTable. The stack's guard page is not set again, so a thread recovers
            // from this once.
            if (Cache && exception->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW && Cache->GetGuestAddressAt(static_cast<std::uintptr_t>(exception->ContextRecord->Rip)))
            {
                CONTEXT* registers = exception->ContextRecord;
                registers->Rsp = reinterpret_cast<ThreadContext*>(registers->R15)->HostRSP - 8;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            guest::FaultKind kind;
            if (!Cache || !ToFaultKind(exception->ExceptionRecord->ExceptionCode, kind))
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            CONTEXT* registers = exception->ContextRecord;
            const auto address = Cache->GetGuestAddressAt(static_cast<std::uintptr_t>(registers->Rip));
            if (!address)
            {
                return EXCEPTION_CONTINUE_SEARCH;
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
            return fail(ErrorCode::AlreadyLoaded, "a fault handler is already installed");
        }
        Cache = &cache;
        ExitStub = exitStub;
        Handle = AddVectoredExceptionHandler(1, HandleException);
        if (!Handle)
        {
            Cache = nullptr;
            return fail(ErrorCode::OutOfMemory, "cannot install the fault handler");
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
