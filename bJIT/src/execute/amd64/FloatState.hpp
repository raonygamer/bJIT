#pragma once

#include <asmjit/x86.h>

#include <cstdint>

// Where lowered code keeps the title's floating state. The x87's registers, TOP and tags
// are the host's, as translated code keeps them: a lowered block finds them there, and
// leaves them there. C0 to C3 are the context's FPUStatus, which holds them among bits of
// a status word the lowering may store whole there, and which its readers leave alone;
// the host's are not the title's. The control word and MXCSR are the host's. The MMX
// registers are the context's MM, apart from the x87's.
//
// Where the title's state goes to host code (the dispatcher, a hook), the stubs put the
// x87 into the context, in FPR by physical number, FPUTop and FPUTags, the host's x87 left
// empty, and take it back after. Code that runs a title instruction as the host's own (the
// generic lowering, a translation rule's x86 code) finds the condition codes in the host's
// where it reads or writes them, and the MMX registers in the host's where it names them.
namespace bjit::amd64
{
    // What host code that runs a title instruction expects of the title's floating state in
    // the host's.
    enum class FloatUse : std::uint8_t
    {
        None,
        // C0 to C3.
        X87,
        // The MMX registers.
        MMX
    };

    // The title's x87 from the host's into the context, the host's left empty with its
    // control word; and back. The flags and every register but R11, R13 and XMM8 are kept.
    void storeX87(asmjit::x86::Assembler& a);
    void loadX87(asmjit::x86::Assembler& a);

    // C0 to C3 from the context into the host's status word, and the host's status word
    // into the context. The flags and every register but R11 and R13 are kept.
    void loadConditions(asmjit::x86::Assembler& a);
    void storeConditions(asmjit::x86::Assembler& a);

    // The MMX registers from the context into the host's, which tags the x87 registers
    // valid and sets TOP to zero as any MMX instruction does, and back.
    void loadMMX(asmjit::x86::Assembler& a);
    void storeMMX(asmjit::x86::Assembler& a);
}
