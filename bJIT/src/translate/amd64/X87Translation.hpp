#pragma once

#include "translate/HostFeatures.hpp"

#include <Zydis/Zydis.h>
#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// amd64's direct translation of the x87 and MMX instructions, as docs/x87.md defines them:
// XMM8 holds ST(0), the context's DoubleFPR the other registers by their physical numbers,
// FPUTop, FPUTags and FPUStatus the rest, and MM the MMX registers. Nothing is re-encoded and
// nothing reaches the host's x87. XMM9 to XMM11, R11 and R14 are scratch; R13 too, but for
// an address memoryOf put there.
//
// The guest's flags stay in the host's: what changes them runs between PUSHFQ and POPFQ
// where they may be read after the instruction, and a guest memory access never runs there,
// so that a fault finds the stack as the block keeps it.
namespace bjit::amd64translation
{
    // What the translations need of the block being built, at the instruction translated.
    class InstructionSite
    {
    public:
        virtual asmjit::x86::Assembler& assembler() noexcept = 0;
        virtual const ZydisDecodedInstruction& instruction() const noexcept = 0;
        virtual const ZydisDecodedOperand& operand(std::uint32_t index) const noexcept = 0;
        // The host register a guest general register is in.
        virtual asmjit::x86::Gp guestRegister(ZydisRegister reg) const = 0;
        // A guest memory operand as the host addresses it, emitting what that needs first;
        // none where it cannot be addressed.
        virtual std::optional<asmjit::x86::Mem> memoryOf(const ZydisDecodedOperand& operand) = 0;
        // After a store to operand: marks the pages it wrote, as the block's plan says.
        virtual bool stored(const ZydisDecodedOperand& operand) = 0;
        // Data placed after the block's code.
        virtual asmjit::x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) = 0;
        // Whether the guest's flags may be read after the instruction.
        virtual bool flagsLiveAfter() const noexcept = 0;
        virtual const HostFeatures& features() const noexcept = 0;

    protected:
        ~InstructionSite() = default;
    };

    // Whether the instruction is the x87's: FISTTP's extension is SSE3.
    bool isX87(const ZydisDecodedInstruction& instruction);
    // Whether it is MMX's: EMMS, or one that names an MMX register.
    bool isMMX(const ZydisDecodedInstruction& instruction, const ZydisDecodedOperand* operands);

    // Each emits the instruction's translation and returns true, or returns false where it
    // has none, having emitted nothing that changes the guest's state.
    bool translateX87(InstructionSite& site);
    // entered says whether the block already made TOP 0 and the tags valid since its last
    // x87 instruction or host code, and is set once it has.
    bool translateMMX(InstructionSite& site, bool& entered);

    // Pops count registers off the stack, tagging them empty, as TranslationEmitter::popX87
    // says.
    void popX87(asmjit::x86::Assembler& assembler, std::uint32_t count);
}
