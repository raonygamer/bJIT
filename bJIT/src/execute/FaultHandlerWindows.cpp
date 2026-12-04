#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "memory/WriteWatch.hpp"
#include "translate/CodeCache.hpp"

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
            const EXCEPTION_RECORD& record = *exception->ExceptionRecord;
            // A write into a page whose writes are tracked: resolved, then retried.
            if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2 && record.ExceptionInformation[0] == 1 && WriteWatch::resolve(record.ExceptionInformation[1]))
            {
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
