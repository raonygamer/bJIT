#pragma once

#include <bjit/Execution.hpp>

#include <cstddef>
#include <cstdint>

namespace bjit
{
    // Work translated code leaves to the dispatcher, which does it and goes on at EIP.
    enum class ServiceRequest : std::uint32_t
    {
        None,
        // RDTSC: EDX:EAX becomes the guest's time-stamp counter.
        ReadTimeStampCounter
    };

    // Where the guest's x87 stack is while translated code that carries it in the host's
    // (EdgeStack::Carried) does not run: in the context's FPR, FPUTop and FPUTags, or still
    // in the host's own, as at that code's edges. The stubs' thunks keep it. Aside: in the
    // image the dispatcher set the host's state aside in, for host code that may use the
    // x87, as the stubs never find it.
    enum class StackHome : std::uint8_t
    {
        Context,
        Host,
        Aside
    };

    // The state of one guest thread while it is not running translated code. Translated code
    // and the execution stubs address it through a register of their own, R15 on amd64
    // and X27 on aarch64, so its layout is part of their ABI. EFLAGS is in the i386's form also
    // on aarch64, whose stubs convert it from and to their own.
    //
    // Laid out by how often translated code reaches each part. The first two cache lines,
    // at offsets a byte's displacement reaches, hold what its blocks and their exits use:
    // the guest's registers, EFLAGS, MXCSR, the x87's top and control, the exits' link
    // and lookup, the stop's record, and the host's MXCSR that handler calls load. Then
    // the x87's other registers and the vector registers; then what only the stubs and
    // the dispatcher use.
    struct alignas(64) ThreadContext
    {
        // In i386 register encoding order: EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI.
        std::uint32_t GPR[8];
        Address EIP;
        std::uint32_t EFLAGS;
        // Zero, so that EFLAGS loads as the quadword popfq expects.
        std::uint32_t EFLAGSHigh;
        std::uint32_t MXCSR;
        std::uint32_t FPUTop;
        std::uint16_t FPUControl;
        // The x87 status word's C0 to C3, in their places; TOP is FPUTop.
        std::uint16_t FPUStatus;
        // The x87 stack's cached top, see DoubleFPR.
        double ST0;
        // The linkable jump the last exit left through, for the dispatcher to point at the
        // block it went on to; zero when the exit was not a linkable one.
        std::uint64_t ExitLink;
        // The indirect branch table translated code looks targets up in, and the host code
        // a target not in it goes to; see BlockLinker.
        std::uint64_t IndirectTable;
        std::uint64_t IndirectMiss;
        // An instruction hook's: the host code translated code goes on at once the hooks
        // return, and the instruction after the hooked one.
        std::uint64_t HookResume;
        // Which x87 registers hold a value: bit i, physical register i, as FXSAVE's
        // abridged tag byte has them.
        std::uint8_t FPUTags;
        StackHome FloatStackHome;
        std::uint16_t HostFPUControl;
        ServiceRequest Service;
        // The guest's FS base: this thread's KPCR.
        Address KPCR;
        Address HookNext;
        StopReason Stop;
        FaultKind Fault;
        Address FaultAddress;
        std::uint32_t HostMXCSR;
        // The x87 registers as doubles, docs/x87.md: ST(i) is DoubleFPR[(FPUTop + i) % 8]
        // but ST(0), which is ST0, the stack's cached top (bil::SlotArray::Cached): the
        // register FPUTop numbers is stale. Translated code for amd64 has ST0 in XMM8.
        double DoubleFPR[8];
        std::uint64_t HostRSP;
        // The translated code that the enter stub jumps to.
        std::uint64_t Target;
        // Where lowered code moves a value between the x87 and another register, which
        // no instruction does: stored and loaded back by the next instruction, with no
        // host code between, so that a block needs no frame for it. No guest state.
        alignas(16) std::uint8_t Exchange[16];
        alignas(16) std::uint8_t XMM[8][16];
        // The execution stubs translated code leaves through, as ExecutionStubTable places them:
        // aarch64's translated code branches to them through these, since its direct branches
        // reach only 128 MB, and its code may be placed farther away.
        std::uint64_t ExitStub;
        std::uint64_t HookStub;
        std::uint64_t CallStub;
        // The dispatcher running the thread, which runs its instruction hooks.
        void* Owner;
        // Translated code's RSP while host code runs from a stub, which runs it below the
        // return frames there.
        std::uint64_t ReturnStack;
        // How far the return frames may grow: a stub that finds RSP below drops them, down
        // to the enter stub's sentinel. See ExecutionStubTable.
        std::uint64_t StackLimit;
        // The host's FPCR while translated code runs with the guest's, which follows MXCSR.
        std::uint64_t HostFPCR;
        // aarch64's only, whose translated code keeps the guest's MMX and x87 state apart from
        // the host's. MM0 to MM7.
        std::uint64_t MM[8];
        // The x87 registers by their physical numbers, f80s as FXSAVE writes them: ST(i) is
        // FPR[(FPUTop + i) % 8].
        alignas(16) std::uint8_t FPR[8][16];
    };

    static_assert(offsetof(ThreadContext, EIP) == 0x20);
    static_assert(offsetof(ThreadContext, EFLAGS) == 0x24);
    // What blocks and their exits reach, in the first two cache lines, at displacements of
    // a byte.
    static_assert(offsetof(ThreadContext, ST0) == 0x38 && offsetof(ThreadContext, HostMXCSR) == 0x7C && offsetof(ThreadContext, DoubleFPR) == 0x80);
    static_assert(offsetof(ThreadContext, XMM) % 16 == 0);
    static_assert(offsetof(ThreadContext, ExitLink) % 8 == 0);
    static_assert(offsetof(ThreadContext, MM) % 8 == 0 && offsetof(ThreadContext, FPR) % 16 == 0);
}
