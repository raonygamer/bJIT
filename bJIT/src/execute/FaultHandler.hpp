#pragma once

#include <bjit/Error.hpp>
#include <bjit/Execution.hpp>

#include <csetjmp>

namespace bjit
{
    class CodeCache;

    // Where a fault in guest memory goes when host code, the interpreter or one of its
    // handlers that lowered code calls, made the access for the guest: back to Point, set
    // with setjmp, with Kind and FaultAddress recorded. A thread's innermost one is current
    // while it lives, and catches faults only while armed, around the interpreter's run or
    // lowered code and nothing else, so that host code's own faults still crash as they
    // would.
    struct FaultRecovery
    {
        std::jmp_buf Point;
        bool Armed = false;
        FaultKind Kind = FaultKind::AccessViolation;
        Address FaultAddress = 0;

        // Makes recovery the thread's current one while it lives.
        class Scope
        {
        public:
            explicit Scope(FaultRecovery& recovery) noexcept;
            ~Scope();
            Scope(const Scope&) = delete;
            Scope& operator=(const Scope&) = delete;

        private:
            FaultRecovery* m_Outer;
        };

        // Disarms the thread's current one while it lives, and arms it again where it was:
        // for the host functions and hooks that code run under it calls, whose own faults
        // crash as they would.
        class Suspension
        {
        public:
            Suspension() noexcept;
            ~Suspension();
            Suspension(const Suspension&) = delete;
            Suspension& operator=(const Suspension&) = delete;

        private:
            FaultRecovery* m_Recovery;
            bool m_Armed;
        };

        // The calling thread's, or null.
        static FaultRecovery* current() noexcept;
    };

    // Turns CPU exceptions raised by translated code into stops: the handler records the
    // fault in the thread's context (R15) and resumes at the exit stub, which returns to the
    // dispatcher. A lowered block keeps the guest's state where the exit stub would not find
    // it: a fault in one of its guarded accesses resumes at that access's landing in the
    // block, which leaves as the block has the state there, and one anywhere else in it is
    // not the guest's. Access violations in guest memory under an armed FaultRecovery, in
    // host code that is no block's, go back to it. Exceptions elsewhere go to the handlers
    // installed before.
    //
    // Process-wide, so one may be installed at a time. Each thread that runs guest code also
    // needs a FaultStack.
    class FaultHandler
    {
    public:
        static Result<FaultHandler> install(const CodeCache& cache, void* exitStub);

        // Once translated code has returned to the dispatcher, well above where its return
        // frames overflowed the host's stack: sets again what the overflow took from the
        // calling thread's stack, where the platform leaves that to the thread.
        static void restoreStack() noexcept;

        FaultHandler() = default;
        FaultHandler(FaultHandler&& other) noexcept;
        FaultHandler& operator=(FaultHandler&& other) noexcept;
        FaultHandler(const FaultHandler&) = delete;
        FaultHandler& operator=(const FaultHandler&) = delete;
        ~FaultHandler();

    private:
        void uninstall() noexcept;

        bool m_Installed = false;
    };
}
