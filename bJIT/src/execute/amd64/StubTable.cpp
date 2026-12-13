#include "execute/StubTable.hpp"

#include "execute/amd64/HostCall.hpp"

#include "execute/ThreadContext.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/amd64/WriteMarks.hpp"

#include <asmjit/x86.h>

#include <cstddef>
#include <format>
#include <iterator>

// The x86-64 stubs. enter jumps to Target with R15 holding the context, R9 the guest's ESP
// and R10 what translated code marks its writes with, see amd64/WriteMarks.hpp. With based
// addressing, R12 holds the guest's base and R9 the guest's ESP plus that base. A return
// lands in its frame's host code with the guest address it returned to in R14D. EFLAGS
// is RFLAGS. Translated code keeps the guest's x87 in the host's.
namespace bjit::execute
{
    namespace
    {
        using namespace asmjit;
        namespace marks = translate::amd64::marks;

        /// The register that holds the thread's context in the stubs and translated code.
        constexpr x86::Gp Context = x86::r15;

        /// A field of the context.
        ///
        /// @param offset Its offset in ThreadContext.
        /// @param size Its size in bytes.
        /// @return The memory operand that addresses it through Context.
        x86::Mem GetField(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(Context, static_cast<std::int32_t>(offset), size);
        }

        /// The end of the XMM registers available in translated code, exclusive.
        constexpr std::uint32_t XMMCount = 16;
        /// XMM8, the first of the registers past the guest's that translated code may keep
        /// values in between instructions: Magnum's stack forwarding stashes in XMM12-15.
        constexpr std::uint32_t FirstUpperXMM = 8;
        /// The space hooks keep XMM8 to XMM15 in, which keeps the 16-byte alignment host code
        /// runs with.
        constexpr std::int32_t StashSaveSize = 8 * 16;
        /// How far below enter's frame return frames may reach: 16384 of them.
        constexpr std::int32_t ReturnStackBudget = 128 * 1024;
        /// ESP's index among the guest's general purpose registers.
        constexpr std::size_t ESP = 4;

        /// Emits the load of the guest's registers from the context, ESP into R9, plus the base
        /// where there is one. MOV and LEA leave the flags alone.
        ///
        /// @param a The assembler to emit into.
        /// @param guestBase The guest's base in R12, or 0 without based addressing.
        void LoadRegisters(x86::Assembler& a, std::uintptr_t guestBase)
        {
            for (std::uint32_t i = 0; i < 8; i++)
            {
                if (i != ESP)
                {
                    a.mov(x86::gpd(i), GetField(offsetof(ThreadContext, GPR) + i * 4, 4));
                }
            }
            a.mov(x86::r9d, GetField(offsetof(ThreadContext, GPR) + ESP * 4, 4));
            if (guestBase != 0)
            {
                a.lea(x86::r9, x86::ptr(x86::r9, x86::r12));
            }
        }

        /// Emits the store of the guest's registers into the context. With a base, R9's low half is
        /// ESP.
        ///
        /// @param a The assembler to emit into.
        void StoreRegisters(x86::Assembler& a)
        {
            for (std::uint32_t i = 0; i < 8; i++)
            {
                a.mov(GetField(offsetof(ThreadContext, GPR) + i * 4, 4), i == ESP ? x86::r9d : x86::gpd(i));
            }
        }

        /// Emits a jump on to the guest address in R14D through the indirect branch table, as
        /// Translator's indirectExit does.
        ///
        /// @param a The assembler to emit into.
        void LookUp(x86::Assembler& a)
        {
            a.mov(x86::r11, GetField(offsetof(ThreadContext, IndirectTable), 8));
            a.movzx(x86::r13d, x86::r14w);
            static_assert(translate::BlockLinker::IndirectIndexBits == 16);
            a.jmp(x86::qword_ptr(x86::r11, x86::r13, 3));
        }
    }

    Result<StubTable> StubTable::Create(JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost)
    {
        CodeHolder code;
        code.init(runtime.environment());
        translate::EncodingErrors errors;
        code.set_error_handler(&errors);
        x86::Assembler a(&code);
        Label exit = a.new_label();
        Label unwind = a.new_label();
        Label sentinel = a.new_label();

        // enter(ThreadContext*). Align RSP after the caller's return address
        // and the ABI's register pushes. The sentinel goes below this frame.
        const auto savedRegisters = amd64::GetSavedRegisters();
        const auto firstSavedXMM = amd64::GetFirstSavedXMM();
        const auto alignment = savedRegisters.size() % 2 == 0 ? 8 : 0;
        const auto xmmSaveSize = (XMMCount - firstSavedXMM) * 16 + alignment;
        for (const x86::Gp& reg : savedRegisters)
        {
            a.push(reg);
        }
        a.sub(x86::rsp, xmmSaveSize);
        for (std::uint32_t i = firstSavedXMM; i < XMMCount; i++)
        {
            a.movups(x86::ptr(x86::rsp, std::int32_t((i - firstSavedXMM) * 16)), x86::xmm(i));
        }
        a.mov(Context, amd64::GetHostArgument(0));
        a.mov(GetField(offsetof(ThreadContext, HostRSP), 8), x86::rsp);
        // The call below puts the sentinel one word below HostRSP.
        a.lea(x86::rax, x86::ptr(x86::rsp, -8 - ReturnStackBudget));
        a.mov(GetField(offsetof(ThreadContext, StackLimit), 8), x86::rax);
        a.stmxcsr(GetField(offsetof(ThreadContext, HostMXCSR), 4));
        a.fnstcw(GetField(offsetof(ThreadContext, HostFPUControl), 2));
        a.ldmxcsr(GetField(offsetof(ThreadContext, MXCSR), 4));
        a.fldcw(GetField(offsetof(ThreadContext, FPUControl), 2));
        for (std::uint32_t i = 0; i < 8; i++)
        {
            a.movups(x86::xmm(i), GetField(offsetof(ThreadContext, XMM) + i * 16, 16));
        }
        if (guestBase != 0)
        {
            a.mov(x86::r12, guestBase);
        }
        a.mov(marks::Map.r64(), reinterpret_cast<std::uint64_t>(guest::WriteMarks::Marks.Pages));
        // Flags last, as MOV and LEA leave them.
        a.push(GetField(offsetof(ThreadContext, EFLAGS), 8));
        a.popfq();
        LoadRegisters(a, guestBase);
        // Pair the guest's final RET with an actual CALL so the processor
        // predicts the return to the sentinel.
        a.call(GetField(offsetof(ThreadContext, Target), 8));

        // sentinel: a return with no host call to return to, the guest address in R14D.
        // The nested call's return has no translated target. Test it without
        // changing the guest's flags, which an unmatched return may still use.
        a.bind(sentinel);
        Label nestedReturn = a.new_label();
        a.mov(x86::r13, x86::rcx);
        a.lea(x86::ecx, x86::ptr(x86::r14, 0u - NestedReturnAddress));
        a.short_().jecxz(x86::ecx, nestedReturn);
        a.mov(x86::rcx, x86::r13);
        a.lea(x86::rsp, x86::ptr(x86::rsp, -8));
        LookUp(a);
        a.bind(nestedReturn);
        a.mov(x86::rcx, x86::r13);
        a.mov(GetField(offsetof(ThreadContext, EIP), 4), x86::r14d);

        // exit: R15 is the context, the guest's registers are live.
        a.bind(exit);
        StoreRegisters(a);
        a.mov(x86::rsp, GetField(offsetof(ThreadContext, HostRSP), 8));
        a.pushfq();
        a.pop(x86::rax);
        a.mov(GetField(offsetof(ThreadContext, EFLAGS), 4), x86::eax);
        // The host ABIs require the direction flag clear.
        a.cld();
        for (std::uint32_t i = 0; i < 8; i++)
        {
            a.movups(GetField(offsetof(ThreadContext, XMM) + i * 16, 16), x86::xmm(i));
        }
        a.stmxcsr(GetField(offsetof(ThreadContext, MXCSR), 4));
        a.fnstcw(GetField(offsetof(ThreadContext, FPUControl), 2));
        a.ldmxcsr(GetField(offsetof(ThreadContext, HostMXCSR), 4));
        a.fldcw(GetField(offsetof(ThreadContext, HostFPUControl), 2));
        // The host's state as enter left it, with RSP at HostRSP and the host's MXCSR.
        a.bind(unwind);
        for (std::uint32_t i = firstSavedXMM; i < XMMCount; i++)
        {
            a.movups(x86::xmm(i), x86::ptr(x86::rsp, std::int32_t((i - firstSavedXMM) * 16)));
        }
        a.add(x86::rsp, xmmSaveSize);
        for (auto it = std::rbegin(savedRegisters); it != std::rend(savedRegisters); ++it)
        {
            a.pop(*it);
        }
        a.ret();

        // miss: an indirect branch whose target is not in the table, with the target in R14D.
        Label miss = a.new_label();
        a.bind(miss);
        a.mov(GetField(offsetof(ThreadContext, EIP), 4), x86::r14d);
        a.jmp(exit);

        // hook and call: as exit, but host code runs below the return frames, 16-byte
        // aligned, and the guest's state is loaded back after it. Frames past StackLimit
        // are dropped first, down to the sentinel. A hook may run anywhere in the guest's
        // code, where XMM8-15, which hold stack values, may be live: those stay on the host
        // stack where host functions do not keep them. A call runs where the guest calls a
        // function, with none of them live. Neither keeps the x87's registers: host code
        // leaves them as it finds them, as BLACK's own does at a host boundary, where the
        // x87 holds no value, or is left in MMX's state by Direct3D's push-buffer calls.
        Label leave = a.new_label();
        // A call keeps of the guest's state what its traits say, see guest::BindingTraits;
        // a hook all of it.
        const auto runHost = [&](HostRunner runner, bool anywhere, guest::BindingTraits traits, Label resume)
        {
            StoreRegisters(a);
            // Stored whether or not they are put back: a guest call from the host function
            // enters with them, the direction flag above all.
            a.pushfq();
            a.pop(x86::rax);
            a.mov(GetField(offsetof(ThreadContext, EFLAGS), 4), x86::eax);
            Label within = a.new_label();
            a.cmp(x86::rsp, GetField(offsetof(ThreadContext, StackLimit), 8));
            a.jae(within);
            a.mov(x86::rsp, GetField(offsetof(ThreadContext, HostRSP), 8));
            a.lea(x86::rsp, x86::ptr(x86::rsp, -8));
            a.bind(within);
            a.mov(GetField(offsetof(ThreadContext, ReturnStack), 8), x86::rsp);
            a.and_(x86::rsp, -16);
            a.cld();
            for (std::uint32_t i = 0; i < 8 && traits.KeepXMM; i++)
            {
                a.movups(GetField(offsetof(ThreadContext, XMM) + i * 16, 16), x86::xmm(i));
            }
            // Stored either way, for a guest call from the host function to enter with.
            a.stmxcsr(GetField(offsetof(ThreadContext, MXCSR), 4));
            a.fnstcw(GetField(offsetof(ThreadContext, FPUControl), 2));
            const bool keepStashes = anywhere && firstSavedXMM > FirstUpperXMM;
            if (keepStashes)
            {
                a.sub(x86::rsp, StashSaveSize);
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    a.movaps(x86::ptr(x86::rsp, static_cast<std::int32_t>(i * 16)), x86::xmm(FirstUpperXMM + i));
                }
            }
            if (traits.UseHostControl)
            {
                a.ldmxcsr(GetField(offsetof(ThreadContext, HostMXCSR), 4));
                a.fldcw(GetField(offsetof(ThreadContext, HostFPUControl), 2));
            }
            else
            {
                // Host code runs with the guest's control words, which a guest call from it
                // would take for the host's as it enters, and give back as it exits: the
                // host's are set aside meanwhile, and the guest's are current after.
                a.sub(x86::rsp, 16);
                a.mov(x86::eax, GetField(offsetof(ThreadContext, HostMXCSR), 4));
                a.mov(x86::dword_ptr(x86::rsp), x86::eax);
                a.movzx(x86::eax, GetField(offsetof(ThreadContext, HostFPUControl), 2));
                a.mov(x86::dword_ptr(x86::rsp, 4), x86::eax);
            }
            a.mov(amd64::GetHostArgument(0), Context);
            a.mov(x86::rax, reinterpret_cast<std::uint64_t>(runner));
            amd64::CallHost(a, x86::rax);
            if (!traits.UseHostControl)
            {
                a.mov(x86::ecx, x86::dword_ptr(x86::rsp));
                a.mov(GetField(offsetof(ThreadContext, HostMXCSR), 4), x86::ecx);
                a.mov(x86::ecx, x86::dword_ptr(x86::rsp, 4));
                a.mov(GetField(offsetof(ThreadContext, HostFPUControl), 2), x86::cx);
                a.add(x86::rsp, 16);
            }
            if (keepStashes)
            {
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    a.movaps(x86::xmm(FirstUpperXMM + i), x86::ptr(x86::rsp, static_cast<std::int32_t>(i * 16)));
                }
            }
            a.test(x86::eax, x86::eax);
            a.jnz(leave);
            if (traits.UseHostControl)
            {
                a.ldmxcsr(GetField(offsetof(ThreadContext, MXCSR), 4));
                a.fldcw(GetField(offsetof(ThreadContext, FPUControl), 2));
            }
            for (std::uint32_t i = 0; i < 8 && traits.KeepXMM; i++)
            {
                a.movups(x86::xmm(i), GetField(offsetof(ThreadContext, XMM) + i * 16, 16));
            }
            a.mov(x86::rsp, GetField(offsetof(ThreadContext, ReturnStack), 8));
            // The host code may have changed what translated code marks its writes with.
            a.mov(marks::Map.r64(), reinterpret_cast<std::uint64_t>(guest::WriteMarks::Marks.Pages));
            if (traits.KeepFlags)
            {
                a.push(GetField(offsetof(ThreadContext, EFLAGS), 8));
                a.popfq();
            }
            // From here on, MOV, LEA, RET and JMP leave the flags as loaded.
            LoadRegisters(a, guestBase);
            a.jmp(resume);
        };

        Label hook = a.new_label();
        Label hookResume = a.new_label();
        a.bind(hook);
        runHost(runHooks, true, guest::BindingTraits{}, hookResume);
        a.bind(hookResume);
        a.jmp(x86::qword_ptr(Context, static_cast<std::int32_t>(offsetof(ThreadContext, HookResume))));

        // Back to the return frame at RSP, with the EIP the host functions left in R14D, as
        // the guest's return goes.
        // One for each of the traits a call may have, see GetCallAddress.
        std::array<Label, CallStubCount> callLabels;
        for (std::uint32_t index = 0; index < CallStubCount; index++)
        {
            callLabels[index] = a.new_label();
            Label callResume = a.new_label();
            a.bind(callLabels[index]);
            runHost(callHost, false, GetCallTraits(index), callResume);
            a.bind(callResume);
            a.mov(x86::r14d, GetField(offsetof(ThreadContext, EIP), 4));
            a.ret();
        }

        // The guest's state is in the context, with EIP where it goes on.
        a.bind(leave);
        a.mov(x86::rsp, GetField(offsetof(ThreadContext, HostRSP), 8));
        a.jmp(unwind);

        void* base = nullptr;
        if (errors.Failed)
        {
            return Fail(ErrorCode::Unsupported, std::format("cannot encode the execution stubs: {}", errors.Message));
        }
        if (asmjit::Error error = runtime._add(&base, &code); error != asmjit::Error::kOk)
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot place the execution stubs: AsmJit error {}", std::uint32_t(error)));
        }
        StubTable stubs;
        stubs.enter = reinterpret_cast<EnterFunction>(base);
        stubs.exit = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(exit);
        stubs.miss = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(miss);
        stubs.sentinel = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(sentinel);
        stubs.hook = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(hook);
        for (std::uint32_t index = 0; index < CallStubCount; index++)
        {
            stubs.calls[index] = static_cast<std::uint8_t*>(base) + code.label_offset_from_base(callLabels[index]);
        }
        stubs.codeEnd = static_cast<std::uint8_t*>(base) + code.code_size();
        return stubs;
    }

    std::array<StubTable::Part, 6> StubTable::GetParts() const noexcept
    {
        // In the order create places them.
        const auto part = [](const char* name, const void* start, const void* end)
        {
            const auto from = reinterpret_cast<std::uintptr_t>(start);
            return Part{ name, from, reinterpret_cast<std::uintptr_t>(end) - from };
        };
        return {
            part("bjit_enter", reinterpret_cast<const void*>(enter), sentinel),
            part("bjit_sentinel", sentinel, exit),
            part("bjit_exit", exit, miss),
            part("bjit_indirect_miss", miss, hook),
            part("bjit_hook_stub", hook, calls[0]),
            part("bjit_call_stubs", calls[0], codeEnd),
        };
    }
}
