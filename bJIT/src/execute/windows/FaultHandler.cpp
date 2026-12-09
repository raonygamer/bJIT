#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Execution.hpp>

#include <csetjmp>
#include <cstdint>
#include <cstdlib>
#include <optional>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <malloc.h>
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

        // The stack a function that a handler resumes in is entered with, below at: aligned
        // as after a call, with room for what the function it calls expects above it.
        constexpr DWORD64 ResumeFrame = 256;

        constexpr DWORD64 resumeStack(DWORD64 at) noexcept
        {
            return ((at - ResumeFrame) & ~DWORD64{ 15 }) - 8;
        }

        // The thread as it goes on once its stack's guard page is set again.
        thread_local CONTEXT s_Overflowed;

        // Sets the guard page that the overflow took, which only code that runs above it
        // can, and goes on where the thread overflowed: without it the next overflow
        // would end the process.
        [[noreturn]] void rearmGuard()
        {
            _resetstkoflw();
            RtlRestoreContext(&s_Overflowed, nullptr);
            std::abort();
        }

        // Back to where the recovery was armed, with no unwinding: generated code's frames,
        // which may lie between, have no tables to unwind by, and a recovery point with no
        // frame is one that longjmp only restores.
        [[noreturn]] void jumpBack(FaultRecovery* recovery)
        {
            reinterpret_cast<_JUMP_BUFFER*>(&recovery->Point)->Frame = 0;
            std::longjmp(recovery->Point, 1);
        }

        LONG CALLBACK handleException(EXCEPTION_POINTERS* exception)
        {
            // Return frames left by guest code that did not return ran out of host stack:
            // they are dropped, down to the sentinel, and the write is made again, once the
            // guard page is back. See ExecutionStubTable.
            if (!s_Cache)
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            CONTEXT* registers = exception->ContextRecord;
            const std::optional<FaultSite> site = s_Cache->faultSiteAt(static_cast<std::uintptr_t>(registers->Rip));
            // Lowered code pushes no return frames, and faults only in its guarded
            // accesses, whose landings it leaves by.
            if (site && site->How == FaultSite::Resume::Nowhere)
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            if (site && site->How == FaultSite::Resume::ExitStub && exception->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
            {
                registers->Rsp = reinterpret_cast<ThreadContext*>(registers->R15)->HostRSP - 8;
                s_Overflowed = *registers;
                registers->Rsp = resumeStack(registers->Rsp);
                registers->Rip = reinterpret_cast<DWORD64>(&rearmGuard);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            FaultKind kind;
            if (!faultKind(exception->ExceptionRecord->ExceptionCode, kind))
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            if (!site)
            {
                // The interpreter's access to guest memory, or that of a handler lowered
                // code called: back to where it was armed, from the thread itself, past
                // the exception's dispatch.
                FaultRecovery* recovery = FaultRecovery::current();
                const EXCEPTION_RECORD& record = *exception->ExceptionRecord;
                if (recovery && recovery->Armed && kind == FaultKind::AccessViolation && record.NumberParameters >= 2 && record.ExceptionInformation[1] - GuestSpace::base() <= UINT32_MAX)
                {
                    recovery->Armed = false;
                    recovery->Kind = kind;
                    recovery->FaultAddress = static_cast<Address>(record.ExceptionInformation[1] - GuestSpace::base());
                    registers->Rcx = reinterpret_cast<DWORD64>(recovery);
                    registers->Rsp = resumeStack(registers->Rsp);
                    registers->Rip = reinterpret_cast<DWORD64>(&jumpBack);
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
                return EXCEPTION_CONTINUE_SEARCH;
            }
            auto* context = reinterpret_cast<ThreadContext*>(registers->R15);
            context->EIP = site->Instruction;
            context->Stop = StopReason::Fault;
            context->Fault = kind;
            context->FaultAddress = 0;
            if (kind == FaultKind::AccessViolation && exception->ExceptionRecord->NumberParameters >= 2)
            {
                context->FaultAddress = static_cast<Address>(exception->ExceptionRecord->ExceptionInformation[1]);
            }
            registers->Rip = site->How == FaultSite::Resume::Landing ? static_cast<DWORD64>(site->Landing) : reinterpret_cast<DWORD64>(s_ExitStub);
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
