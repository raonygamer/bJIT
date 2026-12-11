#include "execute/ExecutionStubTable.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/aarch64/Flags.hpp"
#include "translate/aarch64/Registers.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/a64.h>

#include <cstddef>
#include <format>

// The aarch64 stubs. enter jumps to Target with the guest's state where aarch64/Registers.hpp says;
// a return frame is 16 bytes, the host code a return lands in at its start, and a return
// lands there with the guest address it returned to in W15. The context's EFLAGS is the
// i386's, which enter and exit convert from and to NZCV and the parity register.
namespace bjit
{
    namespace
    {
        using namespace asmjit;
        using namespace aarch64regs;

        a64::Mem field(std::size_t offset)
        {
            return a64::ptr(Context, static_cast<std::int32_t>(offset));
        }

        // The host's callee-saved registers: X19 to X30, then D8 to D15.
        constexpr std::int32_t SavedSize = 12 * 8 + 8 * 8;
        // How far below enter's frame return frames may reach: 8192 of them.
        constexpr std::int32_t ReturnStackBudget = 128 * 1024;
        constexpr std::int32_t FrameSize = 16;

        void saveHost(a64::Assembler& a)
        {
            a.sub(a64::sp, a64::sp, SavedSize);
            for (std::uint32_t i = 0; i < 12; i += 2)
            {
                a.stp(a64::x(19 + i), a64::x(20 + i), a64::ptr(a64::sp, static_cast<std::int32_t>(i * 8)));
            }
            for (std::uint32_t i = 0; i < 8; i += 2)
            {
                a.stp(a64::d(8 + i), a64::d(9 + i), a64::ptr(a64::sp, static_cast<std::int32_t>(96 + i * 8)));
            }
        }

        void restoreHost(a64::Assembler& a)
        {
            for (std::uint32_t i = 0; i < 12; i += 2)
            {
                a.ldp(a64::x(19 + i), a64::x(20 + i), a64::ptr(a64::sp, static_cast<std::int32_t>(i * 8)));
            }
            for (std::uint32_t i = 0; i < 8; i += 2)
            {
                a.ldp(a64::d(8 + i), a64::d(9 + i), a64::ptr(a64::sp, static_cast<std::int32_t>(96 + i * 8)));
            }
            a.add(a64::sp, a64::sp, SavedSize);
        }

        // The guest's registers, flags and FPCR from the context, and what translated code
        // keeps besides: the base and the write marks' map.
        void loadState(a64::Assembler& a, std::uintptr_t guestBase, std::uintptr_t marks)
        {
            a.mov(Base, guestBase);
            a.mov(Marks, marks);
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.ldr(guest(i), field(offsetof(ThreadContext, GPR) + i * 4));
            }
            a.ldr(a64::w9, field(offsetof(ThreadContext, EFLAGS)));
            decomposeFlags(a, a64::w9, a64::w10, a64::w11);
            a.add(a64::x16, Context, offsetof(ThreadContext, XMM));
            for (std::uint32_t i = 0; i < 8; i += 2)
            {
                a.ldp(xmm(i).q(), xmm(i + 1).q(), a64::ptr(a64::x16, static_cast<std::int32_t>(i * 16)));
            }
            a.add(a64::x16, Context, offsetof(ThreadContext, MM));
            for (std::uint32_t i = 0; i < 8; i += 2)
            {
                a.ldp(mm(i).d(), mm(i + 1).d(), a64::ptr(a64::x16, static_cast<std::int32_t>(i * 8)));
            }
            a.ldr(a64::w9, field(offsetof(ThreadContext, MXCSR)));
            loadFPCR(a, a64::w9, a64::w10, a64::w11);
        }

        // The guest's registers and flags into the context, and the host's FPCR back.
        void storeState(a64::Assembler& a)
        {
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.str(guest(i), field(offsetof(ThreadContext, GPR) + i * 4));
            }
            a.ldr(a64::w9, field(offsetof(ThreadContext, EFLAGS)));
            composeFlags(a, a64::w9, a64::w9, a64::w10, a64::w11);
            a.str(a64::w9, field(offsetof(ThreadContext, EFLAGS)));
            a.add(a64::x16, Context, offsetof(ThreadContext, XMM));
            for (std::uint32_t i = 0; i < 8; i += 2)
            {
                a.stp(xmm(i).q(), xmm(i + 1).q(), a64::ptr(a64::x16, static_cast<std::int32_t>(i * 16)));
            }
            a.add(a64::x16, Context, offsetof(ThreadContext, MM));
            for (std::uint32_t i = 0; i < 8; i += 2)
            {
                a.stp(mm(i).d(), mm(i + 1).d(), a64::ptr(a64::x16, static_cast<std::int32_t>(i * 8)));
            }
            // Host code runs with the host's FPCR.
            a.ldr(a64::x16, field(offsetof(ThreadContext, HostFPCR)));
            a.msr(FPCR, a64::x16);
        }

        // Goes on at the guest address in W15 through the indirect branch table, as
        // the aarch64 translation's indirect exits do.
        void lookUp(a64::Assembler& a)
        {
            a.ldr(a64::x16, field(offsetof(ThreadContext, IndirectTable)));
            static_assert(BlockLinker::IndirectIndexBits == 16);
            a.uxth(a64::w17, Target);
            a.ldr(a64::x16, a64::ptr(a64::x16, a64::x17, a64::lsl(3)));
            a.br(a64::x16);
        }
    }

    Result<ExecutionStubTable> ExecutionStubTable::create(JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost, EdgeFlags)
    {
        // Nothing lowers for aarch64 yet: the stubs carry the flags as the direct
        // translator's code has them.
        CodeHolder code;
        code.init(runtime.environment());
        EncodingErrors errors;
        code.set_error_handler(&errors);
        a64::Assembler a(&code);
        const auto marks = reinterpret_cast<std::uintptr_t>(GuestWrites::s_Marks.Pages);
        Label exit = a.new_label();
        Label unwind = a.new_label();
        Label sentinel = a.new_label();

        // enter(ThreadContext*)
        saveHost(a);
        a.mov(Context, a64::x0);
        a.mov(a64::x16, a64::sp);
        a.str(a64::x16, field(offsetof(ThreadContext, HostRSP)));
        a.mrs(a64::x16, FPCR);
        a.str(a64::x16, field(offsetof(ThreadContext, HostFPCR)));
        // The sentinel frame, right below, and how far return frames may go.
        a.adr(a64::x16, sentinel);
        a.str(a64::x16, a64::ptr_pre(a64::sp, -FrameSize));
        a.sub(a64::x16, a64::sp, ReturnStackBudget);
        a.str(a64::x16, field(offsetof(ThreadContext, StackLimit)));
        loadState(a, guestBase, marks);
        a.ldr(a64::x16, field(offsetof(ThreadContext, Target)));
        a.br(a64::x16);

        // exit: the guest's state is live.
        a.bind(exit);
        storeState(a);
        a.ldr(a64::x16, field(offsetof(ThreadContext, HostRSP)));
        a.mov(a64::sp, a64::x16);
        // The host's state as enter left it, with SP at HostRSP.
        a.bind(unwind);
        restoreHost(a);
        a.ret(a64::x30);

        // miss: an indirect branch whose target is not in the table, with the target in W15.
        Label miss = a.new_label();
        a.bind(miss);
        a.str(Target, field(offsetof(ThreadContext, EIP)));
        a.b(exit);

        // sentinel: a return with no host call to return to, the guest address in W15. The
        // frame stays for the next one.
        a.bind(sentinel);
        a.sub(a64::sp, a64::sp, FrameSize);
        lookUp(a);

        // hook and call: as exit, but host code runs below the return frames, and the
        // guest's state is loaded back after it. Frames past StackLimit are dropped first,
        // down to the sentinel.
        Label leave = a.new_label();
        const auto runHost = [&](HostRunner runner, Label resume)
        {
            storeState(a);
            Label within = a.new_label();
            a.ldr(a64::x16, field(offsetof(ThreadContext, StackLimit)));
            a.mov(a64::x17, a64::sp);
            a.cmp(a64::x17, a64::x16);
            a.b(a64::CondCode::kHS, within);
            a.ldr(a64::x16, field(offsetof(ThreadContext, HostRSP)));
            a.sub(a64::sp, a64::x16, FrameSize);
            a.bind(within);
            a.mov(a64::x16, a64::sp);
            a.str(a64::x16, field(offsetof(ThreadContext, ReturnStack)));
            a.mov(a64::x0, Context);
            a.mov(a64::x16, reinterpret_cast<std::uint64_t>(runner));
            a.blr(a64::x16);
            a.cbnz(a64::w0, leave);
            a.ldr(a64::x16, field(offsetof(ThreadContext, ReturnStack)));
            a.mov(a64::sp, a64::x16);
            // The host code may have changed what translated code marks its writes with.
            loadState(a, guestBase, marks);
            a.b(resume);
        };

        Label hook = a.new_label();
        Label hookResume = a.new_label();
        a.bind(hook);
        runHost(runHooks, hookResume);
        a.bind(hookResume);
        a.ldr(a64::x16, field(offsetof(ThreadContext, HookResume)));
        a.br(a64::x16);

        // Back to the return frame at SP, with the EIP the host functions left in W15, as
        // the guest's return goes.
        Label call = a.new_label();
        Label callResume = a.new_label();
        a.bind(call);
        runHost(callHost, callResume);
        a.bind(callResume);
        a.ldr(Target, field(offsetof(ThreadContext, EIP)));
        a.ldr(a64::x30, a64::ptr_post(a64::sp, FrameSize));
        a.ret(a64::x30);

        // The guest's state is in the context, with EIP where it goes on.
        a.bind(leave);
        a.ldr(a64::x16, field(offsetof(ThreadContext, HostRSP)));
        a.mov(a64::sp, a64::x16);
        a.b(unwind);

        void* base = nullptr;
        if (errors.Failed)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot encode the execution stubs: {}", errors.Message));
        }
        if (asmjit::Error error = runtime._add(&base, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the execution stubs: AsmJit error {}", std::uint32_t(error)));
        }
        ExecutionStubTable stubs;
        stubs.m_Enter = reinterpret_cast<EnterFunction>(base);
        stubs.m_Exit = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(exit);
        stubs.m_Miss = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(miss);
        stubs.m_Sentinel = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(sentinel);
        stubs.m_Hook = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(hook);
        stubs.m_Call = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(call);
        stubs.m_Leave = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(leave);
        stubs.m_Stack.Exit[0] = stubs.m_Exit;
        stubs.m_End = static_cast<std::uint8_t*>(base) + code.code_size();
        return stubs;
    }

    std::array<ExecutionStubTable::Part, 12> ExecutionStubTable::parts() const noexcept
    {
        // In the order create places them.
        const auto part = [](const char* name, const void* start, const void* end)
        {
            const auto from = reinterpret_cast<std::uintptr_t>(start);
            return Part{ name, from, reinterpret_cast<std::uintptr_t>(end) - from };
        };
        return {
            part("bjit_enter", reinterpret_cast<const void*>(m_Enter), m_Exit),
            part("bjit_exit_status", m_Exit, m_Exit),
            part("bjit_exit", m_Exit, m_Miss),
            part("bjit_indirect_miss", m_Miss, m_Sentinel),
            part("bjit_sentinel", m_Sentinel, m_Hook),
            part("bjit_hook_stub", m_Hook, m_Call),
            part("bjit_call_stub", m_Call, m_End),
            // None here: the guest's x87 stack is never the host's.
            part("bjit_leave", m_End, m_End),
            part("bjit_store_stack", m_End, m_End),
            part("bjit_load_stack", m_End, m_End),
            part("bjit_exit_stack", m_End, m_End),
            part("bjit_set_aside_stack", m_End, m_End),
        };
    }
}
