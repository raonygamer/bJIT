#pragma once

#include <bjit/Error.hpp>

namespace bjit
{
    class CodeCache;

    // Turns CPU exceptions raised by translated code into stops: the handler records the
    // fault in the thread's context (R15) and resumes at the exit stub, which returns to the
    // dispatcher. Exceptions elsewhere go to the handlers installed before.
    //
    // Process-wide, so one may be installed at a time. On POSIX it also gives the installing
    // thread an alternate signal stack, since the title's stack may be the one that failed.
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
