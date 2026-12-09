#include "execute/ExecutionStubTable.hpp"

#include "execute/amd64/FloatState.hpp"
#include "execute/amd64/HostCall.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/amd64/WriteMarks.hpp"

#include <bjit/Execution.hpp>

#include <asmjit/x86.h>

#include <cstddef>
#include <format>
#include <iterator>

// The x86-64 stubs. enter jumps to Target with R15 holding the context, R9 the guest's ESP
// and R10 what translated code marks its writes with, see amd64/WriteMarks.hpp. With based
// addressing, R12 holds the guest's base and R9 the guest's ESP plus that base. A return
// lands in its frame's host code with the guest address it returned to in R14D. EFLAGS
// is RFLAGS. Translated and lowered code keep the guest's x87 in the host's (see
// amd64/FloatState.hpp): lowered code's goes into the context where host code may read it,
// and back.
namespace bjit
{
    namespace
    {
        using namespace asmjit;

        constexpr x86::Gp s_Context = x86::r15;

        x86::Mem field(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(s_Context, static_cast<std::int32_t>(offset), size);
        }

        // Both host ABIs' callee-saved general purpose registers, and the caller-saved
        // ones of either.
        const x86::Gp s_CalleeSaved[] = { x86::rbx, x86::rbp, x86::rsi, x86::rdi, x86::r12, x86::r13, x86::r14, x86::r15 };
        const x86::Gp s_CallerSaved[] = { x86::rax, x86::rcx, x86::rdx, x86::rsi, x86::rdi, x86::r8, x86::r9, x86::r10, x86::r11 };
        // Windows also preserves XMM6-15; the guest can only touch XMM0-7.
        constexpr std::uint32_t s_SavedXMMCount = 10;
        // After 8 pushes the stack is 8 bytes off alignment.
        constexpr std::int32_t s_XMMSaveSize = s_SavedXMMCount * 16 + 8;
        // FXSAVE's area, which keeps the 16-byte alignment host code runs with.
        constexpr std::int32_t s_FloatingStateSize = 512;
        // How far below enter's frame return frames may reach: 16384 of them.
        constexpr std::int32_t ReturnStackBudget = 128 * 1024;
        constexpr std::size_t ESP = 4;

        // The guest's registers from the context, ESP into R9, plus the base where there
        // is one; MOV and LEA leave the flags alone.
        void loadRegisters(x86::Assembler& a, std::uintptr_t guestBase)
        {
            for (std::uint32_t i = 0; i < 8; i++)
            {
                if (i != ESP)
                {
                    a.mov(x86::gpd(i), field(offsetof(ThreadContext, GPR) + i * 4, 4));
                }
            }
            a.mov(x86::r9d, field(offsetof(ThreadContext, GPR) + ESP * 4, 4));
            if (guestBase != 0)
            {
                a.lea(x86::r9, x86::ptr(x86::r9, x86::r12));
            }
        }

        // The guest's registers into the context; with a base, R9's low half is ESP.
        void storeRegisters(x86::Assembler& a)
        {
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.mov(field(offsetof(ThreadContext, GPR) + i * 4, 4), i == ESP ? x86::r9d : x86::gpd(i));
            }
        }

        // Goes on at the guest address in R14D through the indirect branch table, as
        // Translator's indirectExit does.
        void lookUp(x86::Assembler& a)
        {
            a.mov(x86::r11, field(offsetof(ThreadContext, IndirectTable), 8));
            a.movzx(x86::r13d, x86::r14w);
            static_assert(BlockLinker::IndirectIndexBits == 16);
            a.jmp(x86::qword_ptr(x86::r11, x86::r13, 3));
        }
    }

    Result<ExecutionStubTable> ExecutionStubTable::create(JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost)
    {
        CodeHolder code;
        code.init(runtime.environment());
        EncodingErrors errors;
        code.set_error_handler(&errors);
        x86::Assembler a(&code);
        const bool lowered = executionMode() == ExecutionMode::Lowered;
        Label exit = a.new_label();
        Label unwind = a.new_label();
        Label sentinel = a.new_label();

        // enter(ThreadContext*)
        for (const x86::Gp& reg : s_CalleeSaved)
        {
            a.push(reg);
        }
        a.sub(x86::rsp, s_XMMSaveSize);
        for (std::uint32_t i = 0; i < s_SavedXMMCount; i++)
        {
            a.movups(x86::ptr(x86::rsp, std::int32_t(i * 16)), x86::xmm(6 + i));
        }
        a.mov(s_Context, amd64::hostArgument(0));
        a.mov(field(offsetof(ThreadContext, HostRSP), 8), x86::rsp);
        // The sentinel frame, right below, and how far return frames may go.
        a.lea(x86::rax, x86::ptr(sentinel));
        a.push(x86::rax);
        a.lea(x86::rax, x86::ptr(x86::rsp, -ReturnStackBudget));
        a.mov(field(offsetof(ThreadContext, StackLimit), 8), x86::rax);
        a.stmxcsr(field(offsetof(ThreadContext, HostMXCSR), 4));
        a.fnstcw(field(offsetof(ThreadContext, HostFPUControl), 2));
        a.ldmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
        a.fldcw(field(offsetof(ThreadContext, FPUControl), 2));
        if (lowered)
        {
            amd64::loadX87(a);
        }
        for (std::uint32_t i = 0; i < 8; i++)
        {
            a.movups(x86::xmm(i), field(offsetof(ThreadContext, XMM) + i * 16, 16));
        }
        if (guestBase != 0)
        {
            a.mov(x86::r12, guestBase);
        }
        a.mov(marks::Map.r64(), reinterpret_cast<std::uint64_t>(GuestWrites::s_Marks.Pages));
        // Flags last, as MOV and LEA leave them.
        a.push(field(offsetof(ThreadContext, EFLAGS), 8));
        a.popfq();
        loadRegisters(a, guestBase);
        a.jmp(field(offsetof(ThreadContext, Target), 8));

        // exit: R15 is the context, the guest's registers are live.
        a.bind(exit);
        storeRegisters(a);
        a.mov(x86::rsp, field(offsetof(ThreadContext, HostRSP), 8));
        a.pushfq();
        a.pop(x86::rax);
        a.mov(field(offsetof(ThreadContext, EFLAGS), 4), x86::eax);
        // The host ABIs require the direction flag clear.
        a.cld();
        for (std::uint32_t i = 0; i < 8; i++)
        {
            a.movups(field(offsetof(ThreadContext, XMM) + i * 16, 16), x86::xmm(i));
        }
        a.stmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
        a.fnstcw(field(offsetof(ThreadContext, FPUControl), 2));
        if (lowered)
        {
            amd64::storeX87(a);
        }
        a.ldmxcsr(field(offsetof(ThreadContext, HostMXCSR), 4));
        a.fldcw(field(offsetof(ThreadContext, HostFPUControl), 2));
        // The host's state as enter left it, with RSP at HostRSP and the host's MXCSR.
        a.bind(unwind);
        for (std::uint32_t i = 0; i < s_SavedXMMCount; i++)
        {
            a.movups(x86::xmm(6 + i), x86::ptr(x86::rsp, std::int32_t(i * 16)));
        }
        a.add(x86::rsp, s_XMMSaveSize);
        for (auto it = std::rbegin(s_CalleeSaved); it != std::rend(s_CalleeSaved); ++it)
        {
            a.pop(*it);
        }
        a.ret();

        // miss: an indirect branch whose target is not in the table, with the target in R14D.
        Label miss = a.new_label();
        a.bind(miss);
        a.mov(field(offsetof(ThreadContext, EIP), 4), x86::r14d);
        a.jmp(exit);

        // sentinel: a return with no host call to return to, the guest address in R14D.
        // The frame stays for the next one.
        a.bind(sentinel);
        a.lea(x86::rsp, x86::ptr(x86::rsp, -8));
        lookUp(a);

        // hook and call: as exit, but host code runs below the return frames, 16-byte
        // aligned, and the guest's state is loaded back after it. Frames past StackLimit
        // are dropped first, down to the sentinel. A hook may run anywhere in the guest's
        // code, where the x87 stack and XMM8-15, which hold stack values, may be live:
        // those stay on the host stack. A call runs where the guest calls a function, with
        // none of them live.
        Label leave = a.new_label();
        const auto runHost = [&](HostRunner runner, bool anywhere, Label resume)
        {
            storeRegisters(a);
            a.pushfq();
            a.pop(x86::rax);
            a.mov(field(offsetof(ThreadContext, EFLAGS), 4), x86::eax);
            Label within = a.new_label();
            a.cmp(x86::rsp, field(offsetof(ThreadContext, StackLimit), 8));
            a.jae(within);
            a.mov(x86::rsp, field(offsetof(ThreadContext, HostRSP), 8));
            a.lea(x86::rsp, x86::ptr(x86::rsp, -8));
            a.bind(within);
            a.mov(field(offsetof(ThreadContext, ReturnStack), 8), x86::rsp);
            a.and_(x86::rsp, -16);
            a.cld();
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.movups(field(offsetof(ThreadContext, XMM) + i * 16, 16), x86::xmm(i));
            }
            a.stmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
            a.fnstcw(field(offsetof(ThreadContext, FPUControl), 2));
            if (anywhere && lowered)
            {
                amd64::storeX87(a);
            }
            else if (anywhere)
            {
                a.sub(x86::rsp, s_FloatingStateSize);
                a.fxsave64(x86::ptr(x86::rsp));
                a.fninit();
            }
            a.ldmxcsr(field(offsetof(ThreadContext, HostMXCSR), 4));
            a.fldcw(field(offsetof(ThreadContext, HostFPUControl), 2));
            a.mov(amd64::hostArgument(0), s_Context);
            a.mov(x86::rax, reinterpret_cast<std::uint64_t>(runner));
            amd64::callHost(a, x86::rax);
            if (anywhere && !lowered)
            {
                a.fxrstor64(x86::ptr(x86::rsp));
            }
            a.test(x86::eax, x86::eax);
            a.jnz(leave);
            a.ldmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
            a.fldcw(field(offsetof(ThreadContext, FPUControl), 2));
            if (anywhere && lowered)
            {
                amd64::loadX87(a);
            }
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.movups(x86::xmm(i), field(offsetof(ThreadContext, XMM) + i * 16, 16));
            }
            a.mov(x86::rsp, field(offsetof(ThreadContext, ReturnStack), 8));
            // The host code may have changed what translated code marks its writes with.
            a.mov(marks::Map.r64(), reinterpret_cast<std::uint64_t>(GuestWrites::s_Marks.Pages));
            a.push(field(offsetof(ThreadContext, EFLAGS), 8));
            a.popfq();
            // From here on, MOV, LEA, RET and JMP leave the flags as loaded.
            loadRegisters(a, guestBase);
            a.jmp(resume);
        };

        Label hook = a.new_label();
        Label hookResume = a.new_label();
        a.bind(hook);
        runHost(runHooks, true, hookResume);
        a.bind(hookResume);
        a.jmp(x86::qword_ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, HookResume))));

        // Back to the return frame at RSP, with the EIP the host functions left in R14D, as
        // the guest's return goes.
        Label call = a.new_label();
        Label callResume = a.new_label();
        a.bind(call);
        runHost(callHost, false, callResume);
        a.bind(callResume);
        a.mov(x86::r14d, field(offsetof(ThreadContext, EIP), 4));
        a.ret();

        // The guest's state is in the context, with EIP where it goes on.
        a.bind(leave);
        a.mov(x86::rsp, field(offsetof(ThreadContext, HostRSP), 8));
        a.jmp(unwind);

        // helper: calls the function in R11 with the context and R14, below the caller's
        // frames, 16-byte aligned, after dropping return frames past StackLimit as the hook
        // stub does, keeping the return address. The host ABIs' caller-saved registers and
        // the floating state, which FXSAVE keeps, are the guest's and come back as they
        // were; the flags and R13 are the caller's to keep, as lowered code keeps them.
        Label helper = a.new_label();
        a.bind(helper);
        a.pop(x86::r13);
        Label helperWithin = a.new_label();
        a.cmp(x86::rsp, field(offsetof(ThreadContext, StackLimit), 8));
        a.jae(helperWithin);
        a.mov(x86::rsp, field(offsetof(ThreadContext, HostRSP), 8));
        a.lea(x86::rsp, x86::ptr(x86::rsp, -8));
        a.bind(helperWithin);
        a.push(x86::r13);
        for (const x86::Gp& reg : s_CallerSaved)
        {
            a.push(reg);
        }
        a.mov(x86::r13, x86::rsp);
        a.and_(x86::rsp, -16);
        a.sub(x86::rsp, s_FloatingStateSize);
        a.fxsave64(x86::ptr(x86::rsp));
        a.fninit();
        a.ldmxcsr(field(offsetof(ThreadContext, HostMXCSR), 4));
        a.fldcw(field(offsetof(ThreadContext, HostFPUControl), 2));
        a.cld();
        a.mov(amd64::hostArgument(1), x86::r14);
        a.mov(amd64::hostArgument(0), s_Context);
        amd64::callHost(a, x86::r11);
        a.fxrstor64(x86::ptr(x86::rsp));
        a.mov(x86::rsp, x86::r13);
        for (auto reg = std::rbegin(s_CallerSaved); reg != std::rend(s_CallerSaved); ++reg)
        {
            a.pop(*reg);
        }
        a.ret();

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
        stubs.m_Helper = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(helper);
        stubs.m_End = static_cast<std::uint8_t*>(base) + code.code_size();
        return stubs;
    }

    std::array<ExecutionStubTable::Part, 7> ExecutionStubTable::parts() const noexcept
    {
        // In the order create places them.
        const auto part = [](const char* name, const void* start, const void* end)
        {
            const auto from = reinterpret_cast<std::uintptr_t>(start);
            return Part{ name, from, reinterpret_cast<std::uintptr_t>(end) - from };
        };
        return {
            part("bjit_enter", reinterpret_cast<const void*>(m_Enter), m_Exit),
            part("bjit_exit", m_Exit, m_Miss),
            part("bjit_indirect_miss", m_Miss, m_Sentinel),
            part("bjit_sentinel", m_Sentinel, m_Hook),
            part("bjit_hook_stub", m_Hook, m_Call),
            part("bjit_call_stub", m_Call, m_Helper),
            part("bjit_helper_stub", m_Helper, m_End),
        };
    }
}
