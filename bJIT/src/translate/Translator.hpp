#pragma once

#include "translate/CodeCache.hpp"

#include <bjit/Error.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <optional>
#include <string>

namespace bjit
{
    class HostBindings;
    class ImageMapping;
    class InstructionWatches;

    // Translates blocks of the title's i386 code into x86-64 code with i386 semantics.
    //
    // Translated code keeps the title's eight registers in the host's 32-bit registers and
    // the title's ESP in RSP. 32-bit operations zero-extend, memory operands use 32-bit
    // address size, and stack operations move 4 bytes. R15 holds the ThreadContext; R12 to
    // R14 and XMM8 to XMM11 are scratch. A block ends at a control transfer: a direct one
    // leaves through a jump that BlockLinker links to the next block, an indirect one looks
    // its target up in BlockLinker's table. A block also ends before a bound address, so
    // that reaching it goes through the dispatcher. A watched instruction's translation starts
    // with a patch point; see Recompiler::watchInstruction.
    //
    // Thread-safe: each translation assembles independently, and the runtime's allocator
    // serializes placement.
    class Translator
    {
    public:
        Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const ImageMapping& mapping, const HostBindings& bindings, const InstructionWatches& watches, void* exitStub);

        // Translates the block at entry; empty when entry is not loaded title code.
        Result<std::optional<TranslatedBlock>> translate(Address entry) const;

        // Frees the code of a block that was never published to the cache.
        void discard(std::uintptr_t hostStart) const noexcept;

        // The instruction at address, disassembled, or empty when it is not readable.
        std::string describe(Address address) const;

    private:
        const ZydisDecoder& m_Decoder;
        asmjit::JitRuntime& m_Runtime;
        const ImageMapping& m_Mapping;
        const HostBindings& m_Bindings;
        const InstructionWatches& m_Watches;
        void* m_ExitStub;
        ZydisFormatter m_Formatter{};
    };
}
