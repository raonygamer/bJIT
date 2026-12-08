#pragma once

#include <asmjit/x86.h>

#include <cstdint>

// Lowered blocks keep the title's x87 and MMX state in the context, where bIL's slots have
// it: the x87 registers in FPR by their physical numbers, TOP in FPUTop, C0 to C3 in
// FPUStatus, the tags in FPUTags, and the MMX registers in MM, apart from the x87's. The
// control word stays the host's, as MXCSR does. The host's x87 holds nothing of the
// title's in between, and is the lowering's own to compute with.
//
// Code that runs the title's x87 or MMX instructions as the host's own (an instruction run
// natively, a translation rule's x86 code, a patch point's hook) finds that state in the
// host's, put there before it and taken back after.
namespace bjit::lower::amd64
{
    // What host code expects of the title's floating state.
    enum class FloatUse : std::uint8_t
    {
        None,
        // The x87 registers, TOP, C0 to C3 and the tags.
        X87,
        // The MMX registers, TOP and the tags.
        MMX
    };

    // Puts the title's state from the context into the host's, for use; the flags and
    // every other register but R11, R13 and XMM8 are kept.
    void loadFloatState(asmjit::x86::Assembler& a, FloatUse use);
    // Takes it back from the host's into the context, the host's x87 left empty.
    void storeFloatState(asmjit::x86::Assembler& a, FloatUse use);
}
