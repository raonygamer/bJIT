#pragma once

#include <bjit/Error.hpp>

namespace bjit::translate
{
    class CodeCache;
}

namespace bjit::execute
{

    /// Turns CPU exceptions raised by translated code into stops: the handler records the
    /// fault in the thread's context (R15) and resumes at the exit stub, which returns to the
    /// dispatcher. Exceptions elsewhere go to the handlers installed before.
    ///
    /// Process-wide, so one may be installed at a time. Each thread that runs guest code also
    /// needs a FaultStack.
    class FaultHandler
    {
    public:
        /// Installs the handler.
        ///
        /// @param cache The translated code, which tells the handler whether an exception
        ///        was raised in it, and at which guest instruction.
        /// @param exitStub The exit stub, which the handler resumes at.
        /// @return The handler, AlreadyLoaded where one is installed, or OutOfMemory where
        ///         the system does not install it.
        static Result<FaultHandler> Install(const translate::CodeCache& cache, void* exitStub);

        /// Makes a handler that is not installed.
        FaultHandler() = default;
        /// Takes another handler's installation, leaving it uninstalled.
        ///
        /// @param other The handler to take from.
        FaultHandler(FaultHandler&& other) noexcept;
        /// Uninstalls this handler and takes another's installation, leaving it uninstalled.
        ///
        /// @param other The handler to take from.
        /// @return This handler.
        FaultHandler& operator=(FaultHandler&& other) noexcept;
        FaultHandler(const FaultHandler&) = delete;
        FaultHandler& operator=(const FaultHandler&) = delete;
        /// Uninstalls the handler.
        ~FaultHandler();

    private:
        /// Gives the exceptions back to the handlers installed before. Does nothing where
        /// this handler is not installed.
        void Uninstall() noexcept;

        bool installed = false; ///< Whether this handler is the one installed.
    };
}
