#include "execute/FaultHandler.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Execution.hpp>

#include <csetjmp>
#include <cstdint>
#include <optional>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    namespace
    {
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

        // Windows takes a stack's guard page at its first overflow, and ends the process
        // at the next, which finds no room to raise an exception in. A thread whose return
        // frames overflowed has a guard page of the handler's own from then on, well above
        // the stack's end, so that the handler has room below it: one of two, as the page
        // an overflow reached holds the handler's own frames and cannot be guarded from
        // it. The page the thread's stack has guarded so, or zero.
        thread_local std::uintptr_t s_Guard = 0;

        constexpr std::uintptr_t PageSize = 4096;
        // How far above the stack's end the two pages are.
        constexpr std::uintptr_t LowGuard = 64 * 1024;
        constexpr std::uintptr_t HighGuard = 128 * 1024;
        // The smallest stack that has them.
        constexpr std::uintptr_t GuardedStack = 4 * HighGuard;

        // Guards the one of the two pages that the overflow at reached is not in.
        void guardStack(std::uintptr_t reached) noexcept
        {
            ULONG_PTR low = 0;
            ULONG_PTR high = 0;
            GetCurrentThreadStackLimits(&low, &high);
            if (high - low < GuardedStack)
            {
                return;
            }
            const std::uintptr_t page = (reached & ~(PageSize - 1)) == low + HighGuard ? low + LowGuard : low + HighGuard;
            DWORD before = 0;
            if (VirtualProtect(reinterpret_cast<void*>(page), PageSize, PAGE_READWRITE | PAGE_GUARD, &before))
            {
                s_Guard = page;
            }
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
            // they are dropped, down to the sentinel, and the write is made again, with a
            // guard page for the next time. See ExecutionStubTable.
            if (!s_Cache)
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            CONTEXT* registers = exception->ContextRecord;
            const EXCEPTION_RECORD& raised = *exception->ExceptionRecord;
            const std::optional<FaultSite> site = s_Cache->faultSiteAt(static_cast<std::uintptr_t>(registers->Rip));
            const std::uintptr_t reached = raised.NumberParameters >= 2 ? static_cast<std::uintptr_t>(raised.ExceptionInformation[1]) : 0;
            const bool framed = site && site->How == FaultSite::Resume::ExitStub;
            // The handler's own guard page, which the access took: other code's access
            // goes on with nothing guarded, as it was before the thread overflowed.
            const bool guarded = raised.ExceptionCode == STATUS_GUARD_PAGE_VIOLATION && s_Guard != 0 && (reached & ~(PageSize - 1)) == s_Guard;
            if (guarded)
            {
                s_Guard = 0;
            }
            if (framed && (guarded || raised.ExceptionCode == EXCEPTION_STACK_OVERFLOW))
            {
                registers->Rsp = reinterpret_cast<ThreadContext*>(registers->R15)->HostRSP - 8;
                guardStack(reached);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            // Lowered code reads the stack first where its frames go, and reads it again so;
            // code without one, which keeps nothing on the stack, writes again.
            const bool probed = site && site->How == FaultSite::Resume::Unwind;
            if (probed && (guarded || raised.ExceptionCode == EXCEPTION_STACK_OVERFLOW))
            {
                registers->Rsp = reinterpret_cast<ThreadContext*>(registers->R15)->HostRSP - 8 - site->Below;
                guardStack(reached);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            if (guarded)
            {
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            // Lowered code faults otherwise only in its guarded accesses, whose landings it
            // leaves by.
            if (site && (site->How == FaultSite::Resume::Nowhere || probed))
            {
                return EXCEPTION_CONTINUE_SEARCH;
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
            // The direction flag, which a lowered block's REP MOVS or REP STOS sets to go
            // downward, cleared: the block's landing and what it calls have it clear.
            if (site->How == FaultSite::Resume::Landing)
            {
                constexpr DWORD Direction = 0x400;
                registers->EFlags &= ~Direction;
            }
            registers->Rip = static_cast<DWORD64>(resumeAt(*site));
            return EXCEPTION_CONTINUE_EXECUTION;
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
        s_ExitStatusStub = nullptr;
        m_Installed = false;
    }
}
