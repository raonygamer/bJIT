#pragma once

#include <bjit/guest/Memory.hpp>

#include <asmjit/core.h>

#include <string>

namespace bjit
{
    // The first instruction AsmJit refused to emit, and in the translation of which guest
    // instruction: every emit returns whether it was emitted, and one refused leaves the code
    // without it, so a translation with one is not used.
    class EncodingErrors : public asmjit::ErrorHandler
    {
    public:
        void handle_error(asmjit::Error, const char* message, asmjit::BaseEmitter*) override
        {
            if (!Failed)
            {
                Failed = true;
                Message = message;
                At = Current;
            }
        }

        bool Failed = false;
        std::string Message;
        // The guest instruction being translated, as the translator sets it.
        guest::Address Current = 0;
        guest::Address At = 0;
    };
}
