#include "execute/ExecutionStubTable.hpp"

#include "bil/Flags.hpp"
#include "execute/amd64/HostCall.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/amd64/WriteMarks.hpp"

#include <asmjit/x86.h>

#include <cstddef>
#include <format>
#include <iterator>
#include <utility>

// The amd64 stubs. enter jumps to Target with R15 holding the context, R9 the guest's ESP
// and R10 what translated code marks its writes with, see amd64/WriteMarks.hpp. With based
// addressing, R12 holds the guest's base and R9 the guest's ESP plus that base. A return
// lands in its frame's host code with the guest address it returned to in R14D. EFLAGS
// is RFLAGS, or with EdgeFlags::Status only its status flags are, the host's direction flag
// clear throughout. The direct translators' code keeps the guest's x87 in the host's
// throughout; lowered code keeps the top of its stack there, but none of it where it leaves
// for the stubs, which never touch the stack.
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

        // Both host ABIs' callee-saved general purpose registers.
        const x86::Gp s_CalleeSaved[] = { x86::rbx, x86::rbp, x86::rsi, x86::rdi, x86::r12, x86::r13, x86::r14, x86::r15 };
        // Windows also preserves XMM6-15; the guest can only touch XMM0-7.
        constexpr std::uint32_t s_SavedXMMCount = 10;
        // After 8 pushes the stack is 8 bytes off alignment: with this, enter's frame ends
        // at a 16-byte boundary, which lowered blocks make their frames by.
        constexpr std::int32_t s_XMMSaveSize = s_SavedXMMCount * 16 + 8;
        static_assert((8 + std::size(s_CalleeSaved) * 8 + s_XMMSaveSize) % 16 == 0);
        // XMM8-15, which hold lowered code's values where a hook runs, kept around it: a
        // multiple of 16, which keeps the alignment host code runs with.
        constexpr std::int32_t s_HookXMMSize = 8 * 16;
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

        // A stack thunk's frame: the registers it computes in.
        constexpr std::int32_t s_ThunkFrame = 4 * 8;

        // Opens a thunk's frame, with RAX, RCX, RDX and R8 saved and the flags in RAX:
        // LAHF's five in AH and the overflow flag in AL. LEA and MOV leave the flags alone.
        void openThunk(x86::Assembler& a)
        {
            a.lea(x86::rsp, x86::ptr(x86::rsp, -s_ThunkFrame));
            a.mov(x86::qword_ptr(x86::rsp, 0), x86::rax);
            a.mov(x86::qword_ptr(x86::rsp, 8), x86::rcx);
            a.mov(x86::qword_ptr(x86::rsp, 16), x86::rdx);
            a.mov(x86::qword_ptr(x86::rsp, 24), x86::r8);
            a.lahf();
            a.seto(x86::al);
        }

        // Closes it and returns, with the flags as openThunk found them: the addition
        // overflows where AL is one, and SAHF leaves the overflow flag.
        void closeThunk(x86::Assembler& a)
        {
            a.add(x86::al, 0x7F);
            a.sahf();
            a.mov(x86::rax, x86::qword_ptr(x86::rsp, 0));
            a.mov(x86::rcx, x86::qword_ptr(x86::rsp, 8));
            a.mov(x86::rdx, x86::qword_ptr(x86::rsp, 16));
            a.mov(x86::r8, x86::qword_ptr(x86::rsp, 24));
            a.lea(x86::rsp, x86::ptr(x86::rsp, s_ThunkFrame));
            a.ret();
        }

        // The f80 of the context's register whose physical number ECX holds, by R8.
        x86::Mem contextRegister(x86::Assembler& a)
        {
            static_assert(sizeof(ThreadContext::FPR[0]) == 16);
            constexpr std::uint32_t FloatSize = 10;
            a.mov(x86::r8d, x86::ecx);
            a.shl(x86::r8d, 4);
            return x86::ptr(s_Context, x86::r8, 0, static_cast<std::int32_t>(offsetof(ThreadContext, FPR)), FloatSize);
        }

        // The store thunk of depth entries: the host's stack holds the guest's top ones,
        // ST(i) entry i, and the context the others, its FPUTop the guest's top plus depth;
        // the entries are popped into their registers in the context, which hold a value
        // from here, and FPUTop becomes the guest's top. FSTP of an f80 stores its bits
        // whatever they are.
        void storeStack(x86::Assembler& a, std::uint32_t depth)
        {
            openThunk(a);
            a.mov(x86::ecx, field(offsetof(ThreadContext, FPUTop), 4));
            a.sub(x86::ecx, depth);
            a.and_(x86::ecx, 7);
            a.mov(field(offsetof(ThreadContext, FPUTop), 4), x86::ecx);
            a.movzx(x86::edx, field(offsetof(ThreadContext, FPUTags), 1));
            for (std::uint32_t i = 0; i < depth; i++)
            {
                a.bts(x86::edx, x86::ecx);
                a.fstp(contextRegister(a));
                a.inc(x86::ecx);
                a.and_(x86::ecx, 7);
            }
            a.mov(field(offsetof(ThreadContext, FPUTags), 1), x86::dl);
            closeThunk(a);
        }

        // The load thunk of depth entries, the other way: the host's stack empty and the
        // context holding the guest's whole, the guest's top depth entries pushed from
        // their registers, the deepest first, which hold none in the context from here,
        // and FPUTop the guest's top plus depth. FLD of an f80 raises nothing, whatever
        // its bits.
        void loadStack(x86::Assembler& a, std::uint32_t depth)
        {
            openThunk(a);
            a.mov(x86::ecx, field(offsetof(ThreadContext, FPUTop), 4));
            a.add(x86::ecx, depth - 1);
            a.and_(x86::ecx, 7);
            a.movzx(x86::edx, field(offsetof(ThreadContext, FPUTags), 1));
            for (std::uint32_t i = 0; i < depth; i++)
            {
                a.btr(x86::edx, x86::ecx);
                a.fld(contextRegister(a));
                a.dec(x86::ecx);
                a.and_(x86::ecx, 7);
            }
            a.mov(field(offsetof(ThreadContext, FPUTags), 1), x86::dl);
            a.add(x86::ecx, depth + 1);
            a.and_(x86::ecx, 7);
            a.mov(field(offsetof(ThreadContext, FPUTop), 4), x86::ecx);
            closeThunk(a);
        }

        // EdgeFlags::Status: the host's status flags into the context's EFLAGS, its other
        // bits kept, by scratch; and the context's into the host's flags, the others clear.
        void storeStatus(x86::Assembler& a, const x86::Gp& scratch)
        {
            a.pushfq();
            a.pop(scratch);
            a.and_(scratch.r32(), bil::StatusMask);
            a.and_(field(offsetof(ThreadContext, EFLAGS), 4), static_cast<std::int32_t>(~bil::StatusMask));
            a.or_(field(offsetof(ThreadContext, EFLAGS), 4), scratch.r32());
        }

        void loadStatus(x86::Assembler& a, const x86::Gp& scratch)
        {
            a.mov(scratch.r32(), field(offsetof(ThreadContext, EFLAGS), 4));
            a.and_(scratch.r32(), bil::StatusMask);
            a.push(scratch.r64());
            a.popfq();
        }

    }

    Result<ExecutionStubTable> ExecutionStubTable::create(JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost, EdgeFlags flags)
    {
        // Whether the stubs carry the guest's flags between the context and the host's.
        const bool carried = flags == EdgeFlags::Host;
        const bool status = flags == EdgeFlags::Status;
        CodeHolder code;
        code.init(runtime.environment());
        EncodingErrors errors;
        code.set_error_handler(&errors);
        x86::Assembler a(&code);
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
        // How far return frames may go, below the sentinel's frame, which the call into
        // the guest's code below makes.
        a.lea(x86::rax, x86::ptr(x86::rsp, -8 - ReturnStackBudget));
        a.mov(field(offsetof(ThreadContext, StackLimit), 8), x86::rax);
        a.stmxcsr(field(offsetof(ThreadContext, HostMXCSR), 4));
        a.fnstcw(field(offsetof(ThreadContext, HostFPUControl), 2));
        a.ldmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
        a.fldcw(field(offsetof(ThreadContext, FPUControl), 2));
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
        if (carried)
        {
            a.push(field(offsetof(ThreadContext, EFLAGS), 8));
            a.popfq();
        }
        if (status)
        {
            loadStatus(a, x86::rax);
        }
        loadRegisters(a, guestBase);
        // Called, so that the sentinel's frame is a return the processor predicts: a
        // guest's return to it, as a function called in a nested run returns, leaves the
        // host's returns after it predicted too. CALL and JMP leave the flags.
        a.call(field(offsetof(ThreadContext, Target), 8));
        a.jmp(sentinel);

        // exitStatus: as exit, the status flags still in the host's; R14 is free.
        Label exitStatus = a.new_label();
        if (status)
        {
            a.bind(exitStatus);
            storeStatus(a, x86::r14);
        }
        // exit: R15 is the context, the guest's registers are live.
        a.bind(exit);
        storeRegisters(a);
        a.mov(x86::rsp, field(offsetof(ThreadContext, HostRSP), 8));
        if (carried)
        {
            a.pushfq();
            a.pop(x86::rax);
            a.mov(field(offsetof(ThreadContext, EFLAGS), 4), x86::eax);
            // The host ABIs require the direction flag clear.
            a.cld();
        }
        // The guest's stack stays where it is: the direct translators' in the host's, which
        // the dispatcher sets aside around host code, and lowered code's in the context.
        for (std::uint32_t i = 0; i < 8; i++)
        {
            a.movups(field(offsetof(ThreadContext, XMM) + i * 16, 16), x86::xmm(i));
        }
        a.stmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
        a.fnstcw(field(offsetof(ThreadContext, FPUControl), 2));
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
        // The look-up took R11 and R13.
        Label miss = a.new_label();
        a.bind(miss);
        if (status)
        {
            storeStatus(a, x86::r11);
        }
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
        // code, where XMM8-15, which hold lowered code's values, may be live: those stay on
        // the host stack. A call runs where the guest calls a function, with none of them
        // live. The guest's x87 stack is where exit leaves it.
        Label leave = a.new_label();
        // With EdgeFlags::Status, a call is reached by a linked or an indirect exit, with the
        // status flags in the host's; lowered code stores them before a hook.
        const auto runHost = [&](HostRunner runner, bool anywhere, Label resume)
        {
            storeRegisters(a);
            if (carried)
            {
                a.pushfq();
                a.pop(x86::rax);
                a.mov(field(offsetof(ThreadContext, EFLAGS), 4), x86::eax);
            }
            if (status && !anywhere)
            {
                storeStatus(a, x86::rax);
            }
            Label within = a.new_label();
            a.cmp(x86::rsp, field(offsetof(ThreadContext, StackLimit), 8));
            a.jae(within);
            a.mov(x86::rsp, field(offsetof(ThreadContext, HostRSP), 8));
            a.lea(x86::rsp, x86::ptr(x86::rsp, -8));
            a.bind(within);
            a.mov(field(offsetof(ThreadContext, ReturnStack), 8), x86::rsp);
            a.and_(x86::rsp, -16);
            if (carried)
            {
                a.cld();
            }
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.movups(field(offsetof(ThreadContext, XMM) + i * 16, 16), x86::xmm(i));
            }
            a.stmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
            a.fnstcw(field(offsetof(ThreadContext, FPUControl), 2));
            if (anywhere)
            {
                a.sub(x86::rsp, s_HookXMMSize);
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    a.movups(x86::ptr(x86::rsp, std::int32_t(i * 16)), x86::xmm(8 + i));
                }
            }
            a.ldmxcsr(field(offsetof(ThreadContext, HostMXCSR), 4));
            a.fldcw(field(offsetof(ThreadContext, HostFPUControl), 2));
            a.mov(amd64::hostArgument(0), s_Context);
            a.mov(x86::rax, reinterpret_cast<std::uint64_t>(runner));
            amd64::callHost(a, x86::rax);
            if (anywhere)
            {
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    a.movups(x86::xmm(8 + i), x86::ptr(x86::rsp, std::int32_t(i * 16)));
                }
            }
            a.test(x86::eax, x86::eax);
            a.jnz(leave);
            a.ldmxcsr(field(offsetof(ThreadContext, MXCSR), 4));
            a.fldcw(field(offsetof(ThreadContext, FPUControl), 2));
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.movups(x86::xmm(i), field(offsetof(ThreadContext, XMM) + i * 16, 16));
            }
            a.mov(x86::rsp, field(offsetof(ThreadContext, ReturnStack), 8));
            // The host code may have changed what translated code marks its writes with.
            a.mov(marks::Map.r64(), reinterpret_cast<std::uint64_t>(GuestWrites::s_Marks.Pages));
            if (carried)
            {
                a.push(field(offsetof(ThreadContext, EFLAGS), 8));
                a.popfq();
            }
            if (status && !anywhere)
            {
                loadStatus(a, x86::rax);
            }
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

        // The stack thunks, by depth.
        std::array<Label, StackThunkCount> stores{};
        std::array<Label, StackThunkCount> loads{};
        for (std::uint32_t depth = 1; depth < StackThunkCount; depth++)
        {
            stores[depth] = a.new_label();
            a.bind(stores[depth]);
            storeStack(a, depth);
        }
        for (std::uint32_t depth = 1; depth < StackThunkCount; depth++)
        {
            loads[depth] = a.new_label();
            a.bind(loads[depth]);
            loadStack(a, depth);
        }
        // The exits by depth: what the code's host stack holds stored, and told.
        std::array<Label, StackThunkCount> exits{};
        std::array<Label, StackThunkCount> exitStatuses{};
        for (std::uint32_t depth = 1; depth < StackThunkCount; depth++)
        {
            for (const bool stored : { false, true })
            {
                if (stored && !status)
                {
                    continue;
                }
                Label& label = stored ? exitStatuses[depth] : exits[depth];
                label = a.new_label();
                a.bind(label);
                a.call(stores[depth]);
                a.mov(field(offsetof(ThreadContext, ExitDepth), 1), depth);
                a.jmp(stored ? exitStatus : exit);
            }
        }
        Label aside = a.new_label();

        // setAsideStack(StackImage*): FXSAVE leaves the x87 as it is, which is then left
        // with no exception flagged and every register empty, its top and control word as
        // they were: what host code may find. Faster than FNSAVE, which reinitializes, and
        // than XSAVE of the x87's component alone.
        a.bind(aside);
        a.fxsave64(x86::ptr(amd64::hostArgument(0)));
        a.fnclex();
        for (std::uint32_t i = 0; i < 8; i++)
        {
            a.ffree(x86::st(i));
        }
        a.ret();

        // restoreStack(StackImage*).
        Label restore = a.new_label();
        a.bind(restore);
        a.fxrstor64(x86::ptr(amd64::hostArgument(0)));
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
        stubs.m_ExitStatus = status ? static_cast<std::uint8_t*>(base) + code.label_offset_from_base(exitStatus) : nullptr;
        stubs.m_Miss = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(miss);
        stubs.m_Sentinel = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(sentinel);
        stubs.m_Hook = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(hook);
        stubs.m_Call = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(call);
        stubs.m_Leave = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(leave);
        const auto at = [&](const Label& label) -> void*
        {
            return static_cast<std::uint8_t*>(base) + code.label_offset_from_base(label);
        };
        for (std::uint32_t depth = 1; depth < StackThunkCount; depth++)
        {
            stubs.m_Stack.Store[depth] = at(stores[depth]);
            stubs.m_Stack.Load[depth] = at(loads[depth]);
            stubs.m_Stack.Exit[depth] = at(exits[depth]);
            stubs.m_Stack.ExitStatus[depth] = status ? at(exitStatuses[depth]) : nullptr;
        }
        stubs.m_Stack.Exit[0] = stubs.m_Exit;
        stubs.m_Stack.ExitStatus[0] = stubs.m_ExitStatus;
        stubs.m_SetAsideStack = reinterpret_cast<ImageFunction>(static_cast<std::uint8_t*>(base) + code.label_offset_from_base(aside));
        stubs.m_RestoreStack = reinterpret_cast<ImageFunction>(static_cast<std::uint8_t*>(base) + code.label_offset_from_base(restore));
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
            part("bjit_enter", reinterpret_cast<const void*>(m_Enter), m_ExitStatus != nullptr ? m_ExitStatus : m_Exit),
            part("bjit_exit_status", m_ExitStatus != nullptr ? m_ExitStatus : m_Exit, m_Exit),
            part("bjit_exit", m_Exit, m_Miss),
            part("bjit_indirect_miss", m_Miss, m_Sentinel),
            part("bjit_sentinel", m_Sentinel, m_Hook),
            part("bjit_hook_stub", m_Hook, m_Call),
            part("bjit_call_stub", m_Call, m_Leave),
            part("bjit_leave", m_Leave, m_Stack.Store[1]),
            part("bjit_store_stack", m_Stack.Store[1], m_Stack.Load[1]),
            part("bjit_load_stack", m_Stack.Load[1], m_Stack.Exit[1]),
            part("bjit_exit_stack", m_Stack.Exit[1], reinterpret_cast<const void*>(m_SetAsideStack)),
            // And the dispatcher's, which set the x87 aside around host code.
            part("bjit_set_aside_stack", reinterpret_cast<const void*>(m_SetAsideStack), m_End),
        };
    }
}
