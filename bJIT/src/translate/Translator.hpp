#pragma once

#include "translate/CodeCache.hpp"

#include <bjit/Error.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <optional>
#include <string>

namespace bjit
{
    class ImageMapping;

    // Translates blocks of the title's i386 code into x86-64 code with i386 semantics.
    //
    // Translated code keeps the title's eight registers in the host's 32-bit registers and
    // the title's ESP in RSP. 32-bit operations zero-extend, memory operands use 32-bit
    // address size, and stack operations move 4 bytes. R15 holds the ThreadContext; R13
    // and R14 are scratch. A block ends at a control transfer, storing the next title
    // address in the context and leaving through the exit stub.
    class Translator
    {
    public:
        Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const ImageMapping& mapping, void* exitStub);

        // Translates the block at entry; empty when entry is not loaded title code.
        Result<std::optional<TranslatedBlock>> translate(Address entry);

        // The instruction at address, disassembled, or empty when it is not readable.
        std::string describe(Address address) const;

    private:
        const ZydisDecoder& m_Decoder;
        asmjit::JitRuntime& m_Runtime;
        const ImageMapping& m_Mapping;
        void* m_ExitStub;
        ZydisFormatter m_Formatter{};
    };
}
