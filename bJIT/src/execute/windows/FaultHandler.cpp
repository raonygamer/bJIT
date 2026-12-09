#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Execution.hpp>

#include <csetjmp>
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    namespace
    {
        const CodeCache* s_Cache = nullptr;
        void* s_ExitStub = nullptr;

        // TOP, in the x87 status word.
        constexpr WORD X87Top = 0x3800;
        void* s_Handle = nullptr;

        bool faultKind(DWORD code, FaultKind& kind)
        {
            switch (code)
            {
            case EXCEPTION_ACCESS_VIOLATION:
            case EXCEPTION_IN_PAGE_ERROR:
            case EXCEPTION_DATATYPE_MISALIGNMENT:
                kind = FaultKind::AccessViolation;
                return true;
            case EXCEPTION_ILLEGAL_INSTRUCTION:
            case EXCEPTION_PRIV_INSTRUCTION:
                kind = FaultKind::IllegalInstruction;
                return true;
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
            case EXCEPTION_INT_OVERFLOW:
                kind = FaultKind::Arithmetic;
                return true;
            default:
                return false;
            }
        }

        LONG CALLBACK handleException(EXCEPTION_POINTERS* exception)
        {
            // Return frames left by title code that did not return ran out of host stack:
            // they are dropped, down to the sentinel, and the write is made again. See
            // ExecutionStubTable. The stack's guard page is not set again, so a thread recovers
            // from this once.
            if (s_Cache && exception->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW && s_Cache->titleAddressAt(static_cast<std::uintptr_t>(exception->ContextRecord->Rip)))
            {
                CONTEXT* registers = exception->ContextRecord;
                registers->Rsp = reinterpret_cast<ThreadContext*>(registers->R15)->HostRSP - 8;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            FaultKind kind;
            if (!s_Cache || !faultKind(exception->ExceptionRecord->ExceptionCode, kind))
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            CONTEXT* registers = exception->ContextRecord;
            const auto address = s_Cache->titleAddressAt(static_cast<std::uintptr_t>(registers->Rip));
            if (!address)
            {
                // The interpreter's access to title memory: back to where it was armed.
                // longjmp unwinds out of the exception's dispatch as an __except does.
                FaultRecovery* recovery = FaultRecovery::current();
                const EXCEPTION_RECORD& record = *exception->ExceptionRecord;
                if (recovery && recovery->Armed && kind == FaultKind::AccessViolation && record.NumberParameters >= 2 && record.ExceptionInformation[1] - TitleSpace::base() <= UINT32_MAX)
                {
                    recovery->Armed = false;
                    recovery->Kind = kind;
                    recovery->FaultAddress = static_cast<Address>(record.ExceptionInformation[1] - TitleSpace::base());
                    std::longjmp(recovery->Point, 1);
                }
                return EXCEPTION_CONTINUE_SEARCH;
            }
            auto* context = reinterpret_cast<ThreadContext*>(registers->R15);
            context->EIP = *address;
            context->Stop = StopReason::Fault;
            context->Fault = kind;
            context->FaultAddress = 0;
            if (kind == FaultKind::AccessViolation && exception->ExceptionRecord->NumberParameters >= 2)
            {
                context->FaultAddress = static_cast<Address>(exception->ExceptionRecord->ExceptionInformation[1]);
            }
            // Lowered code keeps values of its own on the host's x87, nothing of the title's:
            // emptied for the code after.
            if (executionMode() == ExecutionMode::Lowered)
            {
                registers->FltSave.TagWord = 0;
                registers->FltSave.StatusWord &= static_cast<WORD>(~X87Top);
            }
            registers->Rip = reinterpret_cast<DWORD64>(s_ExitStub);
            return EXCEPTION_CONTINUE_EXECUTION;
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
        s_Handle = AddVectoredExceptionHandler(1, handleException);
        if (!s_Handle)
        {
            s_Cache = nullptr;
            return fail(ErrorCode::OutOfMemory, "cannot install the fault handler");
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
        RemoveVectoredExceptionHandler(s_Handle);
        s_Handle = nullptr;
        s_Cache = nullptr;
        s_ExitStub = nullptr;
        m_Installed = false;
    }
}
