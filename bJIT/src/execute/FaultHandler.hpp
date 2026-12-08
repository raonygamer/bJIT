#pragma once

#include <bjit/Error.hpp>
#include <bjit/Execution.hpp>

#include <csetjmp>

namespace bjit
{
    class CodeCache;

    // Where a fault in title memory goes when host code, the interpreter, made the access
    // for the title: back to Point, set with setjmp, with Kind and FaultAddress recorded. A
    // thread's innermost one is current while it lives, and catches faults only while armed,
    // around the interpreter's run and nothing else, so that host code's own faults still
    // crash as they would.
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

        // The calling thread's, or null.
        static FaultRecovery* current() noexcept;
    };

    // Turns CPU exceptions raised by translated code into stops: the handler records the
    // fault in the thread's context (R15) and resumes at the exit stub, which returns to the
    // dispatcher. Access violations in title memory under an armed FaultRecovery go back to
    // it. Exceptions elsewhere go to the handlers installed before.
    //
    // Process-wide, so one may be installed at a time. Each thread that runs title code also
    // needs a FaultStack.
    class FaultHandler
    {
    public:
        static Result<FaultHandler> install(const CodeCache& cache, void* exitStub);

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
