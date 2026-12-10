#include "Check.hpp"

#include "execute/ExecutionStubTable.hpp"
#include "execute/ThreadContext.hpp"
#include "execute/amd64/HostCall.hpp"

#include <asmjit/x86.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <random>

// The stubs' thunks that move the guest's floating-point stack between the context and the
// host's x87, called as lowered code calls them: the context in R15, and every register,
// the flags and the control word expected back.
namespace bjit::tests
{
    namespace
    {
        using namespace asmjit;

        // Returns the flags the thunks left, or all ones where they changed a register.
        using Trial = std::uint64_t (*)(ThreadContext*, std::uint64_t flags);

        // What a trial runs on the host's x87 between the load and the store.
        enum class Between : std::uint8_t
        {
            Nothing,
            PushOne,
            AddAndPop
        };

        // The flags a trial sets and reads: overflow, sign, zero, auxiliary, parity, carry.
        constexpr std::uint64_t ArithmeticFlags = 0x8D5;

        std::uint32_t neverRuns(ThreadContext*)
        {
            return 1;
        }

        // A trial: the control word in the context's FPUControl and the flags in flags
        // loaded, the stack loaded, between run, the stack stored, and the control word
        // then found left in HostFPUControl.
        Trial assemble(JitRuntime& runtime, const ExecutionStubTable& stubs, Between between)
        {
            constexpr std::uint64_t Kept[] = { 0x1122334455667788, 0x99AABBCCDDEEFF00, 0x0F1E2D3C4B5A6978 };
            const x86::Gp registers[] = { x86::rax, x86::rcx, x86::rdx };
            const x86::Mem control = x86::word_ptr(x86::r15, static_cast<std::int32_t>(offsetof(ThreadContext, FPUControl)));
            const x86::Mem found = x86::word_ptr(x86::r15, static_cast<std::int32_t>(offsetof(ThreadContext, HostFPUControl)));
            CodeHolder code;
            code.init(runtime.environment());
            x86::Assembler a(&code);
            Label changed = a.new_label();
            Label done = a.new_label();
            a.push(x86::r15);
            a.mov(x86::r8, amd64::hostArgument(1));
            a.mov(x86::r15, amd64::hostArgument(0));
            a.sub(x86::rsp, 8);
            a.fnstcw(x86::word_ptr(x86::rsp));
            a.fldcw(control);
            a.push(x86::r8);
            a.popfq();
            for (std::size_t i = 0; i < std::size(registers); i++)
            {
                a.mov(registers[i], Kept[i]);
            }
            a.mov(x86::r10, reinterpret_cast<std::uint64_t>(stubs.loadStackAddress()));
            a.call(x86::r10);
            switch (between)
            {
            case Between::Nothing:
                break;
            case Between::PushOne:
                a.fld1();
                break;
            case Between::AddAndPop:
                a.faddp(x86::st1);
                break;
            }
            a.mov(x86::r10, reinterpret_cast<std::uint64_t>(stubs.storeStackAddress()));
            a.call(x86::r10);
            a.pushfq();
            a.pop(x86::r8);
            a.fnstcw(found);
            a.fldcw(x86::word_ptr(x86::rsp));
            for (std::size_t i = 0; i < std::size(registers); i++)
            {
                a.mov(x86::r9, Kept[i]);
                a.cmp(registers[i], x86::r9);
                a.jne(changed);
            }
            a.mov(x86::rax, x86::r8);
            a.jmp(done);
            a.bind(changed);
            a.mov(x86::rax, -1);
            a.bind(done);
            a.add(x86::rsp, 8);
            a.pop(x86::r15);
            a.ret();
            Trial trial = nullptr;
            BJIT_CHECK(runtime.add(&trial, &code) == asmjit::Error::kOk);
            return trial;
        }

        using Register = std::array<std::uint8_t, 10>;

        // An f80 of mantissa and its sign and exponent.
        Register float80(std::uint64_t mantissa, std::uint16_t exponent)
        {
            Register value;
            std::memcpy(value.data(), &mantissa, 8);
            std::memcpy(value.data() + 8, &exponent, 2);
            return value;
        }

        Register held(const ThreadContext& context, std::uint32_t number)
        {
            Register value;
            std::memcpy(value.data(), context.FPR[number], value.size());
            return value;
        }

        // A context with any top, any registers held and any bits in all of them.
        ThreadContext anyStack(std::mt19937& random)
        {
            constexpr std::uint16_t Controls[] = { 0x037F, 0x027F, 0x0C7F, 0x0F7F };
            ThreadContext context{};
            context.FPUTop = random() & 7;
            context.FPUTags = static_cast<std::uint8_t>(random());
            context.FPUStatus = 0x4500;
            context.FPUControl = Controls[random() & 3];
            for (auto& bytes : context.FPR)
            {
                for (std::size_t i = 0; i < 10; i++)
                {
                    bytes[i] = static_cast<std::uint8_t>(random());
                }
            }
            return context;
        }

        // Whether the thunks kept what is not the stack's: the registers, the flags, the
        // control word and the status word's conditions.
        void checkKept(const ThreadContext& context, std::uint64_t flags, std::uint64_t result)
        {
            BJIT_CHECK(result != ~std::uint64_t{ 0 });
            BJIT_CHECK((result & ArithmeticFlags) == flags);
            BJIT_CHECK(context.HostFPUControl == context.FPUControl);
            BJIT_CHECK(context.FPUStatus == 0x4500);
        }

        std::uint64_t anyFlags(std::mt19937& random)
        {
            return random() & ArithmeticFlags;
        }

        const TestCase s_RoundTrip("the stack thunks carry the x87 stack to the host and back, bit for bit", []
        {
            JitRuntime runtime;
            auto stubs = ExecutionStubTable::create(runtime, 0, &neverRuns, &neverRuns, EdgeFlags::Context);
            BJIT_CHECK(stubs);
            if (!stubs)
            {
                return;
            }
            const Trial trial = assemble(runtime, *stubs, Between::Nothing);
            if (trial == nullptr)
            {
                return;
            }
            std::mt19937 random(0x87);
            for (std::uint32_t round = 0; round < 500; round++)
            {
                const ThreadContext start = anyStack(random);
                ThreadContext context = start;
                const std::uint64_t flags = anyFlags(random);
                const std::uint64_t result = trial(&context, flags);
                checkKept(context, flags, result);
                BJIT_CHECK(context.FPUTop == start.FPUTop);
                BJIT_CHECK(context.FPUTags == start.FPUTags);
                for (std::uint32_t number = 0; number < 8; number++)
                {
                    BJIT_CHECK(held(context, number) == held(start, number));
                }
            }
        });

        const TestCase s_HostPush("a value the host pushes between the stack thunks is the guest's new top", []
        {
            JitRuntime runtime;
            auto stubs = ExecutionStubTable::create(runtime, 0, &neverRuns, &neverRuns, EdgeFlags::Context);
            BJIT_CHECK(stubs);
            if (!stubs)
            {
                return;
            }
            const Trial trial = assemble(runtime, *stubs, Between::PushOne);
            if (trial == nullptr)
            {
                return;
            }
            std::mt19937 random(0x88);
            for (std::uint32_t round = 0; round < 500; round++)
            {
                ThreadContext start = anyStack(random);
                const std::uint32_t pushed = (start.FPUTop - 1) & 7;
                start.FPUTags &= static_cast<std::uint8_t>(~(1u << pushed));
                ThreadContext context = start;
                const std::uint64_t flags = anyFlags(random);
                const std::uint64_t result = trial(&context, flags);
                checkKept(context, flags, result);
                BJIT_CHECK(context.FPUTop == pushed);
                BJIT_CHECK(context.FPUTags == (start.FPUTags | (1u << pushed)));
                for (std::uint32_t number = 0; number < 8; number++)
                {
                    BJIT_CHECK(held(context, number) == (number == pushed ? float80(0x8000000000000000, 0x3FFF) : held(start, number)));
                }
            }
        });

        // Calls the load thunk as a host function, and leaves the stack in the host's.
        using Load = void (*)(ThreadContext*);

        Load assembleLoad(JitRuntime& runtime, const ExecutionStubTable& stubs)
        {
            CodeHolder code;
            code.init(runtime.environment());
            x86::Assembler a(&code);
            a.push(x86::r15);
            a.mov(x86::r15, amd64::hostArgument(0));
            a.mov(x86::r10, reinterpret_cast<std::uint64_t>(stubs.loadStackAddress()));
            a.call(x86::r10);
            a.pop(x86::r15);
            a.ret();
            Load load = nullptr;
            BJIT_CHECK(runtime.add(&load, &code) == asmjit::Error::kOk);
            return load;
        }

        const TestCase s_Home("homeStack stores the stack the load thunk left in the host's, and FloatStackHome follows it", []
        {
            JitRuntime runtime;
            auto stubs = ExecutionStubTable::create(runtime, 0, &neverRuns, &neverRuns, EdgeFlags::Context, EdgeStack::Carried);
            BJIT_CHECK(stubs);
            if (!stubs)
            {
                return;
            }
            const Load load = assembleLoad(runtime, *stubs);
            if (load == nullptr)
            {
                return;
            }
            std::mt19937 random(0x8A);
            for (std::uint32_t round = 0; round < 200; round++)
            {
                ThreadContext start = anyStack(random);
                start.FPUControl = 0x037F;
                ThreadContext context = start;
                load(&context);
                // The host's stack is the guest's until homeStack: nothing here computes
                // on the x87.
                const bool resident = context.FloatStackHome == StackHome::Host;
                ExecutionStubTable::StackImage first;
                ExecutionStubTable::StackImage second;
                const bool taken = stubs->snapshotStack(first) && stubs->snapshotStack(second);
                stubs->homeStack(context);
                BJIT_CHECK(resident);
                BJIT_CHECK(taken && first == second);
                BJIT_CHECK(context.FloatStackHome == StackHome::Context);
                BJIT_CHECK(context.FPUTop == start.FPUTop);
                BJIT_CHECK(context.FPUTags == start.FPUTags);
                for (std::uint32_t number = 0; number < 8; number++)
                {
                    BJIT_CHECK(held(context, number) == held(start, number));
                }
            }
        });

        const TestCase s_HostPop("a sum the host pops to between the stack thunks is the guest's, one entry up", []
        {
            JitRuntime runtime;
            auto stubs = ExecutionStubTable::create(runtime, 0, &neverRuns, &neverRuns, EdgeFlags::Context);
            BJIT_CHECK(stubs);
            if (!stubs)
            {
                return;
            }
            const Trial trial = assemble(runtime, *stubs, Between::AddAndPop);
            if (trial == nullptr)
            {
                return;
            }
            std::mt19937 random(0x89);
            for (std::uint32_t round = 0; round < 500; round++)
            {
                ThreadContext start = anyStack(random);
                const std::uint32_t top = start.FPUTop;
                const std::uint32_t next = (top + 1) & 7;
                start.FPUTags |= static_cast<std::uint8_t>(1u << top | 1u << next);
                // 1.5 and 2.25, which sum to 3.75 at any precision.
                const Register first = float80(0xC000000000000000, 0x3FFF);
                const Register second = float80(0x9000000000000000, 0x4000);
                std::memcpy(start.FPR[top], first.data(), first.size());
                std::memcpy(start.FPR[next], second.data(), second.size());
                ThreadContext context = start;
                const std::uint64_t flags = anyFlags(random);
                const std::uint64_t result = trial(&context, flags);
                checkKept(context, flags, result);
                BJIT_CHECK(context.FPUTop == next);
                BJIT_CHECK(context.FPUTags == (start.FPUTags & ~(1u << top)));
                for (std::uint32_t number = 0; number < 8; number++)
                {
                    BJIT_CHECK(held(context, number) == (number == next ? float80(0xF000000000000000, 0x4000) : held(start, number)));
                }
            }
        });
    }
}
