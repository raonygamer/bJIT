#pragma once

#include <bjit/guest/Memory.hpp>

#include <asmjit/core.h>

#include <string>

namespace bjit::translate
{
    /// The first instruction AsmJit refused to emit, and in the translation of which guest
    /// instruction: every emit returns whether it was emitted, and one refused leaves the code
    /// without it, so a translation with one is not used.
    class EncodingErrors : public asmjit::ErrorHandler
    {
    public:
        /// Records the error, unless one was recorded before.
        ///
        /// @param message AsmJit's description of the error.
        void handle_error(asmjit::Error, const char* message, asmjit::BaseEmitter*) override
        {
            if (!Failed)
            {
                Failed = true;
                Message = message;
                At = Current;
            }
        }

        bool Failed = false; ///< Whether an instruction was refused.
        std::string Message; ///< AsmJit's description of the first error.
        /// The guest instruction being translated, as the translator sets it.
        guest::Address Current = 0;
        guest::Address At = 0; ///< The guest instruction whose translation had the first error.
    };
}
