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

    // How many values one lowered instruction's operations may have.
    inline constexpr std::size_t LoweredValueCount = 256;
    // How many f80 values a selected block may keep: see FloatSpill.
    inline constexpr std::size_t FloatSpillCount = 32;
    // How many values a selected block's registers may spill: see BlockSpill.
    inline constexpr std::size_t BlockSpillCount = 256;

    // The state of one guest thread while it is not running translated code. Translated code
    // and the execution stubs address it through a register of their own, R15 on x86-64
    // and X27 on A64, so its layout is part of their ABI. EFLAGS is in the i386's form also
    // on A64, whose stubs convert it from and to their own.
    struct ThreadContext
    {
        // In i386 register encoding order: EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI.
        std::uint32_t GPR[8];
        Address EIP;
        std::uint32_t EFLAGS;
        // Zero, so that EFLAGS loads as the quadword popfq expects.
        std::uint32_t EFLAGSHigh;
        std::uint32_t MXCSR;
        std::uint16_t FPUControl;
        std::uint16_t HostFPUControl;
        std::uint32_t HostMXCSR;
        std::uint64_t HostRSP;
        // The translated code that the enter stub jumps to.
        std::uint64_t Target;
        // The linkable jump the last exit left through, for the dispatcher to point at the
        // block it went on to; zero when the exit was not a linkable one.
        std::uint64_t ExitLink;
        // The indirect branch table translated code looks targets up in, and the host code
        // a target not in it goes to; see BlockLinker.
        std::uint64_t IndirectTable;
        std::uint64_t IndirectMiss;
        // The execution stubs translated code leaves through, as ExecutionStubTable places them:
        // A64's translated code branches to them through these, since its direct branches
        // reach only 128 MB, and its code may be placed farther away.
        std::uint64_t ExitStub;
        std::uint64_t HookStub;
        std::uint64_t CallStub;
        // The guest's FS base: this thread's KPCR.
        Address KPCR;
        StopReason Stop;
        Address FaultAddress;
        FaultKind Fault;
        ServiceRequest Service;
        // An instruction hook's: the instruction after the hooked one, and the host code
        // translated code goes on at once the hooks return.
        Address HookNext;
        std::uint64_t HookResume;
        // The dispatcher running the thread, which runs its instruction hooks.
        void* Owner;
        // Translated code's RSP while host code runs from a stub, which runs it below the
        // return frames there.
        std::uint64_t ReturnStack;
        // How far the return frames may grow: a stub that finds RSP below drops them, down
        // to the enter stub's sentinel. See ExecutionStubTable.
        std::uint64_t StackLimit;
        alignas(16) std::uint8_t XMM[8][16];
        // The x87 registers by their physical numbers, f80s as FXSAVE writes them: ST(i) is
        // FPR[(FPUTop + i) % 8].
        alignas(16) std::uint8_t FPR[8][16];
        // A64's only, whose translated code keeps the guest's MMX and x87 state apart from
        // the host's. MM0 to MM7.
        std::uint64_t MM[8];
        // A64's direct translation only: the x87 registers as doubles, ST(i) being
        // DoubleFPR[(FPUTop + i) % 8].
        double DoubleFPR[8];
        std::uint32_t FPUTop;
        // The x87 status word's C0 to C3, in their places; TOP is FPUTop.
        std::uint16_t FPUStatus;
        // Which x87 registers hold a value: bit i, physical register i, as FXSAVE's
        // abridged tag byte has them.
        std::uint8_t FPUTags;
        std::uint8_t Reserved;
        // The host's FPCR while translated code runs with the guest's, which follows MXCSR.
        std::uint64_t HostFPCR;
        // amd64's lowered code: see lower/amd64/InstructionLowering.hpp. The helper stub it
        // runs host functions through; the guest's flags while the instruction being run
        // computes with the host's; its floating state as FXSAVE writes it, where it reads or
        // writes any, with the x87 registers in FPR where it reads or writes those or TOP;
        // and its operations' values, as bil::Cell.
        std::uint64_t HelperStub;
        std::uint64_t FlagsImage;
        alignas(16) std::uint8_t FloatImage[512];
        alignas(16) std::uint8_t LoweredValue[LoweredValueCount][16];
        // amd64's block selection: f80 values the host's x87 computed, kept for more than
        // one use, as FSTP writes them.
        alignas(16) std::uint8_t FloatSpill[FloatSpillCount][16];
        // amd64's block selection: the values its register allocation spills, apart from
        // LoweredValue, which the instructions a selected block runs as they are lowered
        // one by one use in between.
        alignas(16) std::uint8_t BlockSpill[BlockSpillCount][16];
    };

    static_assert(offsetof(ThreadContext, EIP) == 0x20);
    static_assert(offsetof(ThreadContext, EFLAGS) == 0x24);
    static_assert(offsetof(ThreadContext, XMM) % 16 == 0);
    static_assert(offsetof(ThreadContext, ExitLink) % 8 == 0);
    static_assert(offsetof(ThreadContext, MM) % 8 == 0 && offsetof(ThreadContext, DoubleFPR) % 8 == 0 && offsetof(ThreadContext, FPR) % 16 == 0);
    static_assert(offsetof(ThreadContext, FloatImage) % 16 == 0 && offsetof(ThreadContext, LoweredValue) % 16 == 0 && offsetof(ThreadContext, FloatSpill) % 16 == 0 && offsetof(ThreadContext, BlockSpill) % 16 == 0);
}
