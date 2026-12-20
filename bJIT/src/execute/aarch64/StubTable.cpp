#include "execute/StubTable.hpp"

#include "translate/EncodingErrors.hpp"
#include "translate/aarch64/Registers.hpp"

#include <format>

namespace bjit::execute
{
    namespace
    {
        using namespace asmjit;
        using namespace translate::aarch64;

        /// Transfers values at a host boundary. X0-X7 and Q0-Q7 are guest registers.
        /// The floating return convention uses D8-D15, MMX uses D16-D23.
        ///
        /// @param a Destination assembler.
        /// @param load True on the way into translated code.
        /// @param traits Registers the host callback needs to retain.
        /// @param resume Returning from a callback with the prior guest flags in callee-saved registers.
        void Transfer(Assembler& a, bool load, guest::BindingTraits traits, bool resume = false)
        {
            const auto pair = [&](auto first, auto second, std::size_t offset)
            {
                if (load)
                {
                    a.ldp(first, second, Field(offset));
                }
                else
                {
                    a.stp(first, second, Field(offset));
                }
            };
            for (unsigned i = 0; i < 8; i += 2)
            {
                pair(w(i), w(i + 1), offsetof(ThreadContext, GPR) + i * 4);
                if (traits.KeepXMM)
                {
                    pair(q(i), q(i + 1), offsetof(ThreadContext, XMM) + i * 16);
                }
                pair(d(i + 8), d(i + 9), offsetof(ThreadContext, FP) + i * 8);
                pair(d(i + 16), d(i + 17), offsetof(ThreadContext, MM) + i * 8);
            }
            if (load)
            {
                if (!resume)
                {
                    a.ldr(Flags, Field(offsetof(ThreadContext, EFLAGS)));
                    LoadResult(a);
                }
                else if (traits.KeepFlags)
                {
                    // AAPCS64 preserves the deferred results and W21. Rebuild
                    // them only if a hook or nested call changed EFLAGS.
                    const auto unchanged = a.new_label();
                    a.ldp(Target, w12, Field(offsetof(ThreadContext, EIP)));
                    a.cmp(w12, Flags);
                    a.b_eq(unchanged);
                    a.mov(Flags, w12);
                    LoadResult(a);
                    a.bind(unchanged);
                }
                else
                    a.ldr(Target, Field(offsetof(ThreadContext, EIP)));
                // MXCSR and the packed x87 state occupy consecutive words.
                static_assert(offsetof(ThreadContext, FPUStatus) == offsetof(ThreadContext, MXCSR) + 4);
                static_assert(offsetof(ThreadContext, FPUControl) == offsetof(ThreadContext, FPUStatus) + 2);
                a.ldp(w15, Status, Field(offsetof(ThreadContext, MXCSR)));
                SetControl(a, w15);
            }
            else
            {
                PackResult(a);
                a.str(Flags, Field(offsetof(ThreadContext, EFLAGS)));
                a.str(Status, Field(offsetof(ThreadContext, FPUStatus)));
            }
        }
    }

    Result<StubTable> StubTable::Create(JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost)
    {
        CodeHolder code;
        code.init(runtime.environment());
        translate::EncodingErrors errors;
        code.set_error_handler(&errors);
        Assembler a(&code);
        const Label sentinel = a.new_label();
        const Label directMiss = a.new_label();
        const Label exit = a.new_label();
        const Label leave = a.new_label();
        const Label miss = a.new_label();
        const Label hook = a.new_label();
        std::array<Label, CallStubCount> entries;

        // AAPCS64. X18 belongs to Android. SP stays aligned at every instruction.
        a.stp(x29, x30, ptr_pre(sp, -16));
        a.mov(x29, sp);
        // Keep the host FP state in this invocation's frame. X29 is stable
        // even when guest calls have pushed continuations onto the host stack.
        a.mrs(x15, Predicate::SysReg::kFPCR);
        a.mrs(x16, Predicate::SysReg::kFPSR);
        // Reserve the host frame in one step. Independent pair transfers
        // can then use fixed offsets even after a nonlocal guest exit.
        constexpr int FrameSize = 16 * (1 + 5 + 4);
        a.sub(sp, sp, FrameSize);
        a.stp(x15, x16, ptr(x29, -16));
        const auto restoreControl = [&](const Mem& state)
        {
            a.ldp(x15, x16, state);
            a.msr(Predicate::SysReg::kFPCR, x15);
            a.msr(Predicate::SysReg::kFPSR, x16);
        };
        const auto hostRegisters = [&](bool load)
        {
            int offset = -16;
            const auto pair = [&](auto first, auto second)
            {
                offset -= 16;
                if (load)
                    a.ldp(first, second, ptr(x29, offset));
                else
                    a.stp(first, second, ptr(x29, offset));
            };
            for (unsigned i = 19; i < 29; i += 2)
                pair(x(i), x(i + 1));
            for (unsigned i = 8; i < 16; i += 2)
                pair(d(i), d(i + 1));
        };
        hostRegisters(false);
        a.mov(Context, x0);
        a.mov(Base, guestBase);
        a.mov(Pages, reinterpret_cast<std::uintptr_t>(guest::WriteMarks::Marks.Pages));
        a.mov(Written, guest::WriteMarks::Written);
        a.ldr(Indirect, Field(offsetof(ThreadContext, IndirectTable)));
        a.mov(x16, sp);
        a.str(x16, Field(offsetof(ThreadContext, HostRSP)));
        a.sub(x16, x16, 32, lsl(12));
        a.str(x16, Field(offsetof(ThreadContext, StackLimit)));
        Transfer(a, true, {});
        // Match the first guest RET with a native call, including when a
        // host binding re-enters guest code with a nested return address.
        a.ldr(x16, Field(offsetof(ThreadContext, Target)));
        a.blr(x16);

        a.bind(sentinel);
        a.cmn(Target, 0u - NestedReturnAddress);
        a.b_eq(miss);
        LookUp(a);

        // JumpTo leaves X15 pointing at the patchable destination. The guest
        // address immediately following it never changes, even after unlinking.
        a.bind(directMiss);
        a.str(x15, Field(offsetof(ThreadContext, ExitLink)));
        a.ldr(Target, ptr(x15, sizeof(std::uintptr_t)));
        a.str(Target, Field(offsetof(ThreadContext, EIP)));
        a.bind(exit);
        Transfer(a, false, {});
        a.bind(leave);
        hostRegisters(true);
        restoreControl(ptr(x29, -16));
        a.mov(sp, x29);
        a.ldp(x29, x30, ptr_post(sp, 16));
        a.ret(x30);

        a.bind(miss);
        a.str(Target, Field(offsetof(ThreadContext, EIP)));
        a.b(exit);

        const auto invoke = [&](HostRunner function, guest::BindingTraits traits)
        {
            Transfer(a, false, traits);
            a.ldr(x16, Field(offsetof(ThreadContext, StackLimit)));
            a.cmp(sp, x16);
            const Label ready = a.new_label();
            a.b(CondCode::kHS, ready);
            a.ldr(x16, Field(offsetof(ThreadContext, HostRSP)));
            // Abandon unmatched calls and restore the bottom continuation.
            a.mov(sp, x16);
            a.adr(x30, sentinel);
            a.bind(ready);
            a.str(x30, ptr_pre(sp, -16));
            if (traits.UseHostControl)
            {
                restoreControl(ptr(x29, -16));
            }
            a.mov(x0, Context);
            a.mov(x16, reinterpret_cast<std::uintptr_t>(function));
            a.blr(x16);
            a.cbnz(w0, leave);
            a.ldr(x30, ptr_post(sp, 16));
            Transfer(a, true, traits, true);
        };
        a.bind(hook);
        invoke(runHooks, {});
        a.ldr(x16, Field(offsetof(ThreadContext, HookResume)));
        a.br(x16);
        for (std::uint32_t index = 0; index < CallStubCount; ++index)
        {
            entries[index] = a.new_label();
            a.bind(entries[index]);
            invoke(callHost, GetCallTraits(index));
            a.ret(x30);
        }
        if (errors.Failed)
        {
            return Fail(ErrorCode::Unsupported, std::format("cannot encode A64 stubs: {}", errors.Message));
        }
        void* start = nullptr;
        if (auto error = runtime._add(&start, &code); error != asmjit::Error::kOk)
        {
            return Fail(ErrorCode::OutOfMemory, std::format("cannot place A64 stubs: {}", std::uint32_t(error)));
        }
        const auto at = [&](Label label)
        {
            return static_cast<std::uint8_t*>(start) + code.label_offset_from_base(label);
        };
        StubTable result;
        result.enter = reinterpret_cast<EnterFunction>(start);
        result.sentinel = at(sentinel);
        result.directMiss = at(directMiss);
        result.exit = at(exit);
        result.miss = at(miss);
        result.hook = at(hook);
        for (std::uint32_t index = 0; index < CallStubCount; ++index)
        {
            result.calls[index] = at(entries[index]);
        }
        result.codeEnd = static_cast<std::uint8_t*>(start) + code.code_size();
        return result;
    }
}
