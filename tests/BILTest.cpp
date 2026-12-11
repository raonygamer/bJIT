#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include "bil/Builder.hpp"
#include "bil/Interpreter.hpp"
#include "bil/Printer.hpp"
#include "bil/Verifier.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"

#include "magnum/BlockPass.hpp"

#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <print>
#include <random>
#include <string>
#include <string_view>

// bIL's core: blocks built, verified, printed and interpreted against a state of the tests'
// own, with no lifter: what bIL does is checked apart from any architecture.
namespace bjit::tests
{
    namespace
    {
        using namespace bil;

        // The state the tests' blocks run against, and its layout.
        struct State
        {
            std::uint32_t R[4];
            // C at bit 0, Z at bit 1.
            std::uint8_t Flags;
            std::uint8_t Padding[3];
            std::uint64_t Stack[4];
            std::uint64_t Seen[4];
            // Of Stack, as a stack: the entry at its top, and which entries hold a value.
            std::uint32_t Top;
            std::uint8_t Held;
            std::uint8_t MorePadding[3];
        };

        struct TestLayout
        {
            StateLayout Layout;
            std::uint32_t R[4];
            std::uint32_t C;
            std::uint32_t Z;
            std::uint32_t Stack;
            std::uint32_t Seen;
            std::uint32_t Top;
            std::uint32_t Held;

            TestLayout()
            {
                for (std::uint32_t i = 0; i < 4; i++)
                {
                    R[i] = Layout.add(std::format("R{}", i), Type::I32, { static_cast<std::uint32_t>(offsetof(State, R) + i * 4), 0 });
                }
                C = Layout.add("C", Type::I1, { offsetof(State, Flags), 0 });
                Z = Layout.add("Z", Type::I1, { offsetof(State, Flags), 1 });
                Stack = Layout.addArray("S", Type::I64, 4, offsetof(State, Stack), 8);
                Seen = Layout.addArray("N", Type::I64, 4, offsetof(State, Seen), 8);
                Top = Layout.add("T", Type::I32, { offsetof(State, Top), 0 });
                Held = Layout.add("H", Type::I8, { offsetof(State, Held), 0 });
                Layout.makeStack(Stack, Top, Held);
            }
        };

        const TestLayout& layout()
        {
            static const TestLayout s_Layout;
            return s_Layout;
        }

        // Builds a block with build, then prepares and runs it against state.
        BlockExit run(State& state, const std::function<void(Builder&, const TestLayout&)>& build)
        {
            Block block{ .Layout = &layout().Layout, .Start = 0x1000 };
            Builder builder(block);
            builder.setSource(0x1000);
            build(builder, layout());
            auto prepared = Interpreter::prepare(block);
            BJIT_CHECK(prepared);
            if (!prepared)
            {
                std::println(stderr, "{}\n{}", prepared.error().Message, print(block));
                return {};
            }
            Interpreter interpreter;
            return interpreter.run(*prepared, &state);
        }

        // What operation leaves of left and right, of type, through R0.
        std::uint64_t binary(Opcode code, Type type, std::uint64_t left, std::uint64_t right)
        {
            State state{};
            std::uint64_t result = 0;
            Block block{ .Layout = &layout().Layout };
            Builder builder(block);
            const Value value = builder.binary(code, builder.constant(type, left), builder.constant(type, right));
            // Into a slot of the type's width: the stack array's, at a constant index.
            const Value wide = type == Type::I64 ? value : builder.convert(Opcode::ZeroExtend, Type::I64, value);
            builder.setStateAt(layout().Stack, builder.constant(Type::I32, 0), wide);
            builder.jump(0);
            auto prepared = Interpreter::prepare(block);
            BJIT_CHECK(prepared);
            if (prepared)
            {
                Interpreter interpreter;
                interpreter.run(*prepared, &state);
                result = state.Stack[0];
            }
            return result;
        }

        bool flag(Opcode code, std::uint32_t left, std::uint32_t right, bool carry)
        {
            State state{};
            run(state, [&](Builder& b, const TestLayout& l)
            {
                const Value set = b.flag(code, b.constant(Type::I32, left), b.constant(Type::I32, right), b.constant(Type::I1, carry));
                b.setState(l.C, set);
                b.jump(0);
            });
            return (state.Flags & 1) != 0;
        }

        const TestCase s_Prints("bIL prints operations by bIL's names and the layout's", []
        {
            Block block{ .Layout = &layout().Layout, .Start = 0x11000 };
            Builder b(block);
            b.setSource(0x11000);
            const Value r1 = b.getState(layout().R[1]);
            const Value sum = b.binary(Opcode::Add, r1, b.constant(Type::I32, 4));
            b.setState(layout().R[1], sum);
            b.setSource(0x11003);
            b.setState(layout().Z, b.compare(Opcode::Equal, sum, b.constant(Type::I32, 0)));
            b.store(sum, b.load(Type::I32, r1, Ordering::Shared), Ordering::Local);
            b.jump(0x11008);
            BJIT_CHECK(verify(block));
            const std::string_view expected =
                "block 0x00011000\n"
                "  ; 0x00011000\n"
                "  %0 = getstate s1 (R1)\n"
                "  %1 = const.i32 0x4\n"
                "  %2 = add.i32 %0, %1\n"
                "  setstate s1 (R1), %2\n"
                "  ; 0x00011003\n"
                "  %4 = const.i32 0x0\n"
                "  %5 = eq.i32 %2, %4\n"
                "  setstate s5 (Z), %5\n"
                "  %7 = load.i32 %0, shared\n"
                "  store.i32 %2, %7, local\n"
                "  jump 0x00011008\n";
            const std::string text = print(block);
            BJIT_CHECK(text == expected);
            if (text != expected)
            {
                std::println(stderr, "{}", text);
            }
        });

        const TestCase s_Verifies("bIL's verifier rejects ill-formed blocks", []
        {
            const auto rejects = [](const std::function<void(Builder&)>& build)
            {
                Block block{ .Layout = &layout().Layout };
                Builder b(block);
                build(b);
                return !verify(block).has_value();
            };
            // Well formed, as the cases below are not.
            BJIT_CHECK(!rejects([](Builder& b)
            {
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.getState(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.jump(0);
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.binary(Opcode::Add, b.constant(Type::I32, 1), b.constant(Type::I16, 1));
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.setState(layout().C, b.constant(Type::I32, 1));
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.constant(Type::I8, 0x100);
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.getStateAt(layout().R[0], b.constant(Type::I32, 0));
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.extract(Type::I8, b.constant(Type::I32, 0), 28, 8);
                b.jump(0);
            }));
            // From the top of an array that is no stack, past a stack's entries, of
            // another type than they are, and no entry popped.
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.getStateFromTop(layout().Seen, 0);
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.getStateFromTop(layout().Stack, 4);
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.pushState(layout().Stack, b.constant(Type::I32, 0));
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.popState(layout().Stack, 0);
                b.jump(0);
            }));
            BJIT_CHECK(!rejects([](Builder& b)
            {
                b.popState(layout().Stack, 4);
                b.jump(0);
            }));
            // A depth: from none to the stack's length.
            BJIT_CHECK(!rejects([](Builder& b)
            {
                b.holdState(layout().Stack, 0);
                b.holdState(layout().Stack, 4);
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.holdState(layout().Stack, 5);
                b.jump(0);
            }));
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.holdState(layout().Seen, 0);
                b.jump(0);
            }));
            // An operand that is no earlier result.
            {
                Block block{ .Layout = &layout().Layout };
                block.Operations.push_back({ .Code = Opcode::Not, .Operands = { 1 } });
                Builder b(block);
                b.constant(Type::I32, 0);
                b.jump(0);
                BJIT_CHECK(!verify(block));
            }
            BJIT_CHECK(rejects([](Builder& b)
            {
                b.branch(b.constant(Type::I32, 1), 0, 0);
            }));
        });

        const TestCase s_Arithmetic("bIL's integer operations compute as i386 does", []
        {
            BJIT_CHECK(binary(Opcode::Add, Type::I32, 0xFFFFFFFF, 2) == 1);
            BJIT_CHECK(binary(Opcode::Add, Type::I8, 0xFF, 0xFF) == 0xFE);
            BJIT_CHECK(binary(Opcode::Sub, Type::I16, 0, 1) == 0xFFFF);
            BJIT_CHECK(binary(Opcode::Mul, Type::I16, 0xFFFF, 0xFFFF) == 1);
            BJIT_CHECK(binary(Opcode::Mul, Type::I32, 0x10000, 0x10000) == 0);
            BJIT_CHECK(binary(Opcode::MulHighUnsigned, Type::I32, 0xFFFFFFFF, 0xFFFFFFFF) == 0xFFFFFFFE);
            BJIT_CHECK(binary(Opcode::MulHighSigned, Type::I32, 0xFFFFFFFF, 0xFFFFFFFF) == 0);
            BJIT_CHECK(binary(Opcode::MulHighSigned, Type::I32, 0x80000000, 2) == 0xFFFFFFFF);
            BJIT_CHECK(binary(Opcode::MulHighUnsigned, Type::I64, ~0ull, ~0ull) == ~0ull - 1);
            BJIT_CHECK(binary(Opcode::MulHighSigned, Type::I64, ~0ull, ~0ull) == 0);
            BJIT_CHECK(binary(Opcode::MulHighSigned, Type::I64, 0x8000000000000000ull, 2) == ~0ull);
            BJIT_CHECK(binary(Opcode::MulHighSigned, Type::I64, 0x123456789ull, 0xFFFFFFFFFFFFFFF0ull) == ~0ull);
            BJIT_CHECK(binary(Opcode::DivUnsigned, Type::I32, 100, 7) == 14);
            BJIT_CHECK(binary(Opcode::RemUnsigned, Type::I32, 100, 7) == 2);
            BJIT_CHECK(binary(Opcode::DivSigned, Type::I32, static_cast<std::uint32_t>(-100), 7) == static_cast<std::uint32_t>(-14));
            BJIT_CHECK(binary(Opcode::RemSigned, Type::I32, static_cast<std::uint32_t>(-100), 7) == static_cast<std::uint32_t>(-2));
            BJIT_CHECK(binary(Opcode::ShiftLeft, Type::I32, 1, 33) == 2);
            BJIT_CHECK(binary(Opcode::ShiftRight, Type::I8, 0x80, 7) == 1);
            BJIT_CHECK(binary(Opcode::ShiftRightArithmetic, Type::I8, 0x80, 7) == 0xFF);
            BJIT_CHECK(binary(Opcode::ShiftRightArithmetic, Type::I32, 0x80000000, 31) == 0xFFFFFFFF);
            BJIT_CHECK(binary(Opcode::RotateLeft, Type::I16, 0x8001, 1) == 0x0003);
            BJIT_CHECK(binary(Opcode::RotateRight, Type::I32, 1, 1) == 0x80000000);
            BJIT_CHECK(binary(Opcode::Xor, Type::I32, 0xF0F0, 0xFFFF) == 0x0F0F);
        });

        const TestCase s_Flags("bIL's carries and overflows are i386's CF and OF", []
        {
            // add and adc
            BJIT_CHECK(flag(Opcode::AddCarry, 0xFFFFFFFF, 1, false));
            BJIT_CHECK(!flag(Opcode::AddCarry, 0xFFFFFFFE, 1, false));
            BJIT_CHECK(flag(Opcode::AddCarry, 0xFFFFFFFF, 0, true));
            BJIT_CHECK(flag(Opcode::AddCarry, 0xFFFFFFFF, 0xFFFFFFFF, true));
            BJIT_CHECK(flag(Opcode::AddOverflow, 0x7FFFFFFF, 1, false));
            BJIT_CHECK(!flag(Opcode::AddOverflow, 0xFFFFFFFF, 1, false));
            BJIT_CHECK(flag(Opcode::AddOverflow, 0x7FFFFFFF, 0, true));
            BJIT_CHECK(flag(Opcode::AddOverflow, 0x80000000, 0x80000000, false));
            // sub, sbb and cmp
            BJIT_CHECK(flag(Opcode::SubBorrow, 0, 1, false));
            BJIT_CHECK(!flag(Opcode::SubBorrow, 1, 1, false));
            BJIT_CHECK(flag(Opcode::SubBorrow, 1, 1, true));
            BJIT_CHECK(flag(Opcode::SubBorrow, 0, 0xFFFFFFFF, true));
            BJIT_CHECK(flag(Opcode::SubOverflow, 0x80000000, 1, false));
            BJIT_CHECK(!flag(Opcode::SubOverflow, 0, 1, false));
            BJIT_CHECK(flag(Opcode::SubOverflow, 0x80000000, 0, true));
            BJIT_CHECK(flag(Opcode::SubOverflow, 0x7FFFFFFF, 0xFFFFFFFF, false));
        });

        const TestCase s_Bits("bIL's bitfields, conversions and counts", []
        {
            State state{};
            state.R[0] = 0x11223344;
            run(state, [](Builder& b, const TestLayout& l)
            {
                const Value r0 = b.getState(l.R[0]);
                // AH, then AH replaced: as an i386 lifter reads and writes partial registers.
                const Value high = b.extract(Type::I8, r0, 8, 8);
                b.setState(l.R[1], b.convert(Opcode::SignExtend, Type::I32, b.convert(Opcode::Truncate, Type::I8, b.binary(Opcode::Add, b.convert(Opcode::ZeroExtend, Type::I32, high), b.constant(Type::I32, 0x50)))));
                b.setState(l.R[0], b.insert(r0, b.constant(Type::I8, 0xAB), 8, 8));
                b.setState(l.R[2], b.unary(Opcode::PopCount, r0));
                b.setState(l.R[3], b.binary(Opcode::Or, b.unary(Opcode::LeadingZeros, b.constant(Type::I32, 0)), b.unary(Opcode::ByteSwap, b.unary(Opcode::TrailingZeros, b.constant(Type::I32, 0x100)))));
                b.jump(0);
            });
            BJIT_CHECK(state.R[0] == 0x1122AB44);
            BJIT_CHECK(state.R[1] == 0xFFFFFF83);
            BJIT_CHECK(state.R[2] == 10);
            BJIT_CHECK(state.R[3] == (32 | 0x08000000));
        });

        const TestCase s_Estimates("bIL's single reciprocals are the estimates Intel's SSE gives", []
        {
            State state{};
            run(state, [](Builder& b, const TestLayout& l)
            {
                const auto estimate = [&](Opcode code, std::uint32_t bits)
                {
                    return b.convert(Opcode::Bitcast, Type::I32, b.unary(code, b.constant(Type::F32, bits)));
                };
                b.setState(l.R[0], estimate(Opcode::FRecip, 0x3F800000));
                b.setState(l.R[1], estimate(Opcode::FRecip, 0x40400000));
                b.setState(l.R[2], estimate(Opcode::FRSqrt, 0x3F800000));
                b.setState(l.R[3], estimate(Opcode::FRSqrt, 0x40000000));
                b.jump(0);
            });
            // 1 / 1, 1 / 3, 1 / sqrt(1) and 1 / sqrt(2), at 12 bits: not 1, 0x3EAAAAAB, 1 and
            // 0x3F3504F3.
            BJIT_CHECK(state.R[0] == 0x3F7FF000);
            BJIT_CHECK(state.R[1] == 0x3EAAA000);
            BJIT_CHECK(state.R[2] == 0x3F7FF000);
            BJIT_CHECK(state.R[3] == 0x3F34F800);
        });

        const TestCase s_State("bIL's slots, bits and slot arrays read and write their homes", []
        {
            State state{};
            state.Flags = 0x2;
            state.Stack[1] = 0x1111;
            const BlockExit exit = run(state, [](Builder& b, const TestLayout& l)
            {
                // Z to C, Z cleared; S[9 mod 4] = S[1] + 1; branch on C.
                const Value z = b.getState(l.Z);
                b.setState(l.C, z);
                b.setState(l.Z, b.unary(Opcode::Not, z));
                const Value index = b.constant(Type::I32, 9);
                b.setStateAt(l.Stack, index, b.binary(Opcode::Add, b.getStateAt(l.Stack, index), b.constant(Type::I64, 1)));
                b.branch(b.getState(l.C), 0x2000, 0x3000);
            });
            BJIT_CHECK(state.Flags == 0x1);
            BJIT_CHECK(state.Stack[1] == 0x1112);
            BJIT_CHECK(exit.Kind == ExitKind::Jump && exit.Target == 0x2000);
        });

        const TestCase s_Stack("bIL's stacks push, pop, read and write from their tops", []
        {
            State state{};
            state.Top = 1;
            state.Held = 0x2;
            state.Stack[1] = 0x1111;
            run(state, [](Builder& b, const TestLayout& l)
            {
                // Onto S1: 0x22 at S0, then 0x33 at S3, the top wrapping; S0 is read from
                // the top and written over, S3 popped, and its value left.
                b.pushState(l.Stack, b.constant(Type::I64, 0x22));
                b.pushState(l.Stack, b.constant(Type::I64, 0x33));
                b.setStateAt(l.Seen, b.constant(Type::I32, 0), b.getStateFromTop(l.Stack, 1));
                b.setStateAt(l.Seen, b.constant(Type::I32, 1), b.getStateFromTop(l.Stack, 2));
                b.setStateFromTop(l.Stack, 1, b.constant(Type::I64, 0x44));
                b.setStateFromTop(l.Stack, 3, b.constant(Type::I64, 0x55));
                b.popState(l.Stack, 1);
                b.jump(0);
            });
            BJIT_CHECK(state.Top == 0);
            BJIT_CHECK(state.Held == 0x7);
            BJIT_CHECK(state.Stack[0] == 0x44 && state.Stack[1] == 0x1111 && state.Stack[2] == 0x55 && state.Stack[3] == 0x33);
            BJIT_CHECK(state.Seen[0] == 0x22 && state.Seen[1] == 0x1111);

            // Two entries from the top at S3 hold a value, S3 and S0, wrapping, and S1 and
            // S2 none; the bits past the stack's are kept, and the entries' values.
            State held{};
            held.Top = 3;
            held.Held = 0xF6;
            held.Stack[1] = 0x1111;
            run(held, [](Builder& b, const TestLayout& l)
            {
                b.holdState(l.Stack, 2);
                b.jump(0);
            });
            BJIT_CHECK(held.Top == 3 && held.Held == 0xF9 && held.Stack[1] == 0x1111);

            Block block{ .Layout = &layout().Layout, .Start = 0x11000 };
            Builder b(block);
            b.setSource(0x11000);
            b.pushState(layout().Stack, b.getStateFromTop(layout().Stack, 2));
            b.setStateFromTop(layout().Stack, 1, b.constant(Type::I64, 7));
            b.popState(layout().Stack, 2);
            b.holdState(layout().Stack, 1);
            b.jump(0x11002);
            BJIT_CHECK(verify(block));
            const std::string_view expected =
                "block 0x00011000\n"
                "  ; 0x00011000\n"
                "  %0 = getstatefromtop s6 (S)[2]\n"
                "  pushstate s6 (S), %0\n"
                "  %2 = const.i64 0x7\n"
                "  setstatefromtop s6 (S)[1], %2\n"
                "  popstate s6 (S), 2\n"
                "  holdstate s6 (S), 1\n"
                "  jump 0x00011002\n";
            BJIT_CHECK(print(block) == expected);
            if (print(block) != expected)
            {
                std::println(stderr, "{}", print(block));
            }
        });

        // What a block leaves of a state, run as it is.
        State leftBy(const Block& block, const State& entered)
        {
            State state = entered;
            auto prepared = Interpreter::prepare(block);
            BJIT_CHECK(prepared);
            if (!prepared)
            {
                std::println(stderr, "{}\n{}", prepared.error().Message, print(block));
                return state;
            }
            Interpreter interpreter;
            interpreter.run(*prepared, &state);
            return state;
        }

        const TestCase s_NarrowsTruncations("Magnum computes a truncation of a wide operation of extensions in the narrow type, where its low bits are the operands' own", []
        {
            const TestLayout& l = layout();
            // Each of R0 and R1 extended to 64 bits, op'd, and truncated back into R2.
            const auto blockOf = [&](Opcode code, Opcode leftExtension, Opcode rightExtension, std::optional<std::uint32_t> count)
            {
                Block block{ .Layout = &l.Layout, .Start = 0x1000 };
                Builder b(block);
                b.setSource(0x1000);
                const Value left = b.convert(leftExtension, Type::I64, b.getState(l.R[0]));
                const Value right = b.convert(rightExtension, Type::I64, count ? b.constant(Type::I32, *count) : b.getState(l.R[1]));
                b.setState(l.R[2], b.convert(Opcode::Truncate, Type::I32, b.binary(code, left, right)));
                b.jump(0x2000);
                return block;
            };
            // Whether simplified, the truncation is the narrow operation, and it leaves
            // what the block did.
            const auto narrowed = [&](const Block& block)
            {
                Block simplified = block;
                magnum::simplify(simplified);
                BJIT_CHECK(verify(simplified));
                for (const std::uint32_t value : { 0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x12345678u })
                {
                    for (const std::uint32_t other : { 0u, 3u, 0x9u, 0x80000001u, 0xFFFFFFFEu })
                    {
                        State entered{};
                        entered.R[0] = value;
                        entered.R[1] = other;
                        BJIT_CHECK(leftBy(block, entered).R[2] == leftBy(simplified, entered).R[2]);
                    }
                }
                return std::ranges::none_of(simplified.Operations, [](const Operation& operation)
                {
                    return operation.Code == Opcode::Truncate;
                });
            };
            for (const Opcode code : { Opcode::Add, Opcode::Sub, Opcode::Mul, Opcode::And, Opcode::Or, Opcode::Xor })
            {
                BJIT_CHECK(narrowed(blockOf(code, Opcode::SignExtend, Opcode::SignExtend, std::nullopt)));
                BJIT_CHECK(narrowed(blockOf(code, Opcode::ZeroExtend, Opcode::SignExtend, std::nullopt)));
            }
            BJIT_CHECK(narrowed(blockOf(Opcode::ShiftLeft, Opcode::SignExtend, Opcode::ZeroExtend, 31)));
            BJIT_CHECK(narrowed(blockOf(Opcode::ShiftRight, Opcode::ZeroExtend, Opcode::ZeroExtend, 9)));
            BJIT_CHECK(narrowed(blockOf(Opcode::ShiftRightArithmetic, Opcode::SignExtend, Opcode::ZeroExtend, 9)));
            // A shift's bits from above the narrow type, or by as many as it has or more,
            // stay wide.
            BJIT_CHECK(!narrowed(blockOf(Opcode::ShiftRight, Opcode::SignExtend, Opcode::ZeroExtend, 9)));
            BJIT_CHECK(!narrowed(blockOf(Opcode::ShiftRightArithmetic, Opcode::ZeroExtend, Opcode::ZeroExtend, 9)));
            BJIT_CHECK(!narrowed(blockOf(Opcode::ShiftLeft, Opcode::ZeroExtend, Opcode::ZeroExtend, 32)));
            BJIT_CHECK(!narrowed(blockOf(Opcode::ShiftRight, Opcode::ZeroExtend, Opcode::ZeroExtend, std::nullopt)));
        });

        const TestCase s_FoldsFlagsOfConstants("Magnum folds a condition of the flags of constants and a branch on it, but not one of a flag left unspecified or taken from before", []
        {
            const TestLayout& l = layout();
            // test of 1 and 3, a branch on the condition; and the flag read, into R2.
            const auto blockOf = [&](FlagsKind kind, std::uint32_t code, bool bit, std::optional<std::uint32_t> constant)
            {
                Block block{ .Layout = &l.Layout, .Start = 0x1000 };
                Builder b(block);
                b.setSource(0x1000);
                const Value left = constant ? b.constant(Type::I32, *constant) : b.getState(l.R[0]);
                // Before an inc, flags of a value not constant.
                const Value flags = kind == FlagsKind::Increment ? b.flagsOf(kind, { left }, b.flagsOf(FlagsKind::Logic, { b.getState(l.R[1]) })) : b.flagsOf(kind, { b.binary(Opcode::And, left, b.constant(Type::I32, 3)) });
                const Value holds = bit ? b.flagBit(flags, Flag::AF) : b.condition(code, flags);
                b.setState(l.R[2], b.convert(Opcode::ZeroExtend, Type::I32, holds));
                b.branch(holds, 0x2000, 0x3000);
                return block;
            };
            // Whether simplified the block branches no more, and it leaves what it did.
            const auto folded = [&](const Block& block)
            {
                Block simplified = block;
                magnum::simplify(simplified);
                BJIT_CHECK(verify(simplified));
                for (const std::uint32_t other : { 0u, 0x80000000u })
                {
                    State entered{};
                    entered.R[0] = 1;
                    entered.R[1] = other;
                    BJIT_CHECK(leftBy(block, entered).R[2] == leftBy(simplified, entered).R[2]);
                }
                return std::ranges::none_of(simplified.Operations, [](const Operation& operation)
                {
                    return operation.Code == Opcode::Branch;
                });
            };
            // ZF and SF of 1 & 3, PF too; a jump where the branch was, to where it went.
            for (const std::uint32_t code : { 4u, 5u, 8u, 10u, 11u })
            {
                BJIT_CHECK(folded(blockOf(FlagsKind::Logic, code, false, 1)));
            }
            Block jumped = blockOf(FlagsKind::Logic, 4, false, 1);
            magnum::simplify(jumped);
            BJIT_CHECK(jumped.Operations.back().Code == Opcode::Jump && jumped.Operations.back().Immediate == 0x3000);
            // Of a value not constant; AF, which logic leaves unspecified; CF, which inc takes
            // from the flags before.
            BJIT_CHECK(!folded(blockOf(FlagsKind::Logic, 4, false, std::nullopt)));
            BJIT_CHECK(!folded(blockOf(FlagsKind::Logic, 0, true, 1)));
            BJIT_CHECK(!folded(blockOf(FlagsKind::Increment, 2, false, 1)));
            BJIT_CHECK(folded(blockOf(FlagsKind::Increment, 4, false, 0xFFFFFFFF)));
        });

        const TestCase s_SimplifiesLanes("Magnum reads a lane where it was inserted, and an insertion over one of the same lane replaces it", []
        {
            namespace slots = lift::slots;
            Block block{ .Layout = &lift::guestLayout(), .Start = 0x1000 };
            Builder b(block);
            b.setSource(0x1000);
            const Value vector = b.getState(slots::XMM);
            const Value first = b.vector(Opcode::InsertLane, LaneFormat::I32x4, { vector, b.getState(slots::EAX) }, 0);
            const Value lane = b.getState(slots::EBX);
            const Value second = b.vector(Opcode::InsertLane, LaneFormat::I32x4, { first, lane }, 0);
            const Value same = b.vector(Opcode::ExtractLane, LaneFormat::I32x4, { second }, 0);
            const Value other = b.vector(Opcode::ExtractLane, LaneFormat::I32x4, { second }, 1);
            const Value word = b.vector(Opcode::ExtractLane, LaneFormat::I16x8, { second }, 0);
            b.setState(slots::ECX, same);
            b.setState(slots::EDX, other);
            b.setState(slots::ESI, b.convert(Opcode::ZeroExtend, Type::I32, word));
            b.setState(slots::XMM + 1, second);
            b.jump(0x2000);
            BJIT_CHECK(verify(block));
            magnum::simplify(block);
            BJIT_CHECK(verify(block));
            const auto stored = [&](std::uint32_t slot)
            {
                const auto found = std::ranges::find_if(block.Operations, [&](const Operation& operation)
                {
                    return operation.Code == Opcode::SetState && operation.Immediate == slot;
                });
                BJIT_CHECK(found != block.Operations.end());
                return found == block.Operations.end() ? 0u : found->Operands[0];
            };
            // The lane inserted; another lane of the vector inserted into; a lane of
            // another format, of the insertion still; the last insertion, of the vector.
            BJIT_CHECK(stored(slots::ECX) == lane.Index);
            BJIT_CHECK(block.Operations[stored(slots::EDX)].Operands[0] == vector.Index);
            BJIT_CHECK(block.Operations[block.Operations[stored(slots::ESI)].Operands[0]].Operands[0] == second.Index);
            BJIT_CHECK(block.Operations[stored(slots::XMM + 1)].Operands[0] == vector.Index);
        });

        const TestCase s_UndefinedFlags("The interpreter keeps which flags no definition gave a value, and notes a read of them", []
        {
            namespace slots = lift::slots;
            Block block{ .Layout = &lift::guestLayout(), .Start = 0x1000 };
            Builder b(block);
            b.setSource(0x1000);
            const Value a = b.getState(slots::EAX);
            const Value product = b.flagsOf(FlagsKind::MultiplyUnsigned, { a, b.getState(slots::EBX) });
            b.setSource(0x1004);
            const Value carry = b.condition(2, product);
            b.setSource(0x1008);
            const Value zero = b.condition(4, product);
            b.setSource(0x100C);
            // A rotation by 1 defines CF and OF, and keeps the others as they were.
            const Value rotated = b.flagsOf(FlagsKind::RotateLeft, { a, b.getState(slots::ECX) }, product);
            const Value incremented = b.flagsOf(FlagsKind::Increment, { a }, product);
            b.setState(slots::ESI, b.convert(Opcode::ZeroExtend, Type::I32, carry));
            b.setState(slots::EDI, b.convert(Opcode::ZeroExtend, Type::I32, zero));
            b.setState(slots::EDX, b.convert(Opcode::ZeroExtend, Type::I32, b.flagBit(incremented, Flag::ZF)));
            b.setState(slots::Status, rotated);
            b.jump(0x2000);
            auto prepared = Interpreter::prepare(block);
            BJIT_CHECK(prepared);
            if (!prepared)
            {
                return;
            }
            ThreadContext state{};
            // EAX, ECX and EBX, in the i386's order.
            state.GPR[0] = 3;
            state.GPR[1] = 1;
            state.GPR[3] = 5;
            Interpreter interpreter;
            interpreter.run(*prepared, &state);
            constexpr std::uint32_t Unspecified = bitOf(Flag::PF) | bitOf(Flag::AF) | bitOf(Flag::ZF) | bitOf(Flag::SF);
            // CF is defined: only the read of ZF is noted, as left by the multiplication.
            BJIT_CHECK(interpreter.unspecifiedRead().Reader == 0x1008);
            BJIT_CHECK(interpreter.unspecifiedRead().LeftBy == 0x1000);
            BJIT_CHECK(interpreter.unspecifiedRead().Flags == bitOf(Flag::ZF));
            BJIT_CHECK(interpreter.undefinedStatus() == Unspecified);
            BJIT_CHECK(interpreter.undefinedStatusSource() == 0x1000);

            // An increment defines what the multiplication did not, and reads none of it.
            Block defined{ .Layout = &lift::guestLayout(), .Start = 0x1000 };
            Builder d(defined);
            d.setSource(0x1000);
            const Value x = d.getState(slots::EAX);
            const Value multiplied = d.flagsOf(FlagsKind::MultiplyUnsigned, { x, x });
            d.setSource(0x1004);
            const Value after = d.flagsOf(FlagsKind::Increment, { x }, multiplied);
            d.setState(slots::ESI, d.convert(Opcode::ZeroExtend, Type::I32, d.condition(4, after)));
            d.setState(slots::Status, after);
            d.jump(0x2000);
            auto ready = Interpreter::prepare(defined);
            BJIT_CHECK(ready);
            if (ready)
            {
                interpreter.run(*ready, &state);
                BJIT_CHECK(interpreter.unspecifiedRead().Flags == 0);
                BJIT_CHECK(interpreter.undefinedStatus() == 0);
            }
        });

        const TestCase s_StackExpands("bIL's stack operations do what the state operations they expand to do, optimized or not", []
        {
            std::mt19937 random(0x5B1);
            const auto below = [&](std::uint32_t limit)
            {
                return static_cast<std::uint32_t>(random() % limit);
            };
            const TestLayout& l = layout();
            for (int program = 0; program < 400; program++)
            {
                Block block{ .Layout = &l.Layout, .Start = 0x1000 };
                Builder b(block);
                b.setSource(0x1000);
                std::uint32_t seen = 0;
                // What the block reads, it writes where the states compared show it.
                const auto see = [&](Value value)
                {
                    const Value at = b.constant(Type::I32, seen++ % 4);
                    b.setStateAt(l.Seen, at, b.binary(Opcode::Xor, b.getStateAt(l.Seen, at), value));
                };
                const auto wide = [&](Value value)
                {
                    return b.convert(Opcode::ZeroExtend, Type::I64, value);
                };
                // An index into the stack: a constant, or one from the top.
                const auto index = [&]
                {
                    return below(2) == 0 ? b.constant(Type::I32, below(9)) : b.binary(Opcode::Add, b.getState(l.Top), b.constant(Type::I32, below(5)));
                };
                const int steps = 4 + static_cast<int>(below(40));
                for (int step = 0; step < steps; step++)
                {
                    b.setSource(0x1000 + static_cast<Address>(step));
                    switch (below(21))
                    {
                    case 0:
                    case 1:
                    case 2:
                        see(b.getStateFromTop(l.Stack, below(4)));
                        break;
                    case 3:
                    case 4:
                    case 5:
                        b.setStateFromTop(l.Stack, below(4), b.constant(Type::I64, random()));
                        break;
                    case 6:
                    case 7:
                    case 8:
                        b.pushState(l.Stack, b.constant(Type::I64, random()));
                        break;
                    case 9:
                    case 10:
                    case 11:
                        b.popState(l.Stack, 1 + below(4));
                        break;
                    case 12:
                        see(wide(b.getState(l.Top)));
                        break;
                    case 13:
                        b.setState(l.Top, b.constant(Type::I32, below(3) == 0 ? random() : below(4)));
                        break;
                    case 14:
                        see(wide(b.getState(l.Held)));
                        break;
                    case 15:
                        b.setState(l.Held, b.constant(Type::I8, below(0x100)));
                        break;
                    case 16:
                        see(b.getStateAt(l.Stack, index()));
                        break;
                    case 17:
                        b.setStateAt(l.Stack, index(), b.constant(Type::I64, random()));
                        break;
                    case 18:
                        see(b.getState(l.Stack + below(4)));
                        break;
                    case 19:
                        b.holdState(l.Stack, below(5));
                        break;
                    default:
                        if (below(3) == 0)
                        {
                            b.barrier();
                        }
                        else
                        {
                            b.setState(l.Stack + below(4), b.constant(Type::I64, random()));
                        }
                        break;
                    }
                }
                b.jump(0x2000);
                BJIT_CHECK(verify(block));
                Block expanded = block;
                magnum::expandStackOperations(expanded);
                BJIT_CHECK(verify(expanded));
                BJIT_CHECK(std::ranges::none_of(expanded.Operations, [](const Operation& operation)
                {
                    const Shape shape = info(operation.Code).Shape;
                    return shape == Shape::GetStateFromTop || shape == Shape::SetStateFromTop || shape == Shape::PushState || shape == Shape::PopState || shape == Shape::HoldState;
                }));
                // The passes on the operations themselves, kept for a lowering that takes
                // them on its host's stack.
                Block optimized = block;
                magnum::optimize(optimized, magnum::StackOperations::Kept);
                BJIT_CHECK(verify(optimized));
                Block both = expanded;
                magnum::optimize(both);
                State entered{};
                for (std::uint64_t& entry : entered.Stack)
                {
                    entry = random();
                }
                // A top that is no entry's number too: every operation takes it modulo
                // the stack's length.
                entered.Top = below(4) == 0 ? static_cast<std::uint32_t>(random()) : below(4);
                entered.Held = static_cast<std::uint8_t>(below(0x100));
                const State left = leftBy(block, entered);
                bool same = true;
                for (const Block* other : { &expanded, &optimized, &both })
                {
                    const State others = leftBy(*other, entered);
                    same = same && std::ranges::equal(left.R, others.R) && left.Flags == others.Flags && std::ranges::equal(left.Stack, others.Stack) && std::ranges::equal(left.Seen, others.Seen) && left.Top == others.Top && left.Held == others.Held;
                }
                BJIT_CHECK(same);
                if (!same)
                {
                    std::println(stderr, "{}\nexpanded:\n{}\noptimized:\n{}\nboth:\n{}", print(block), print(expanded), print(optimized), print(both));
                    break;
                }
            }
        });

        const TestCase s_Effects("bIL tells which operations touch guest state, may end a block or access the guest's memory", []
        {
            constexpr Effects None = 0;
            constexpr Effects Reads = effectsOf({ Effect::ReadsState });
            constexpr Effects Writes = effectsOf({ Effect::WritesState });
            constexpr Effects Leaves = effectsOf({ Effect::Leaves });
            constexpr Effects Memory = effectsOf({ Effect::AccessesMemory });
            for (const Opcode computing : { Opcode::Const, Opcode::Add, Opcode::Mul, Opcode::MulHighSigned, Opcode::Extract, Opcode::Insert, Opcode::Select, Opcode::FAdd, Opcode::VShiftLeft, Opcode::SignMask, Opcode::Barrier, Opcode::Fence })
            {
                BJIT_CHECK(effects(computing) == None);
            }
            BJIT_CHECK(effects(Opcode::GetState) == Reads && effects(Opcode::GetStateAt) == Reads);
            BJIT_CHECK(effects(Opcode::SetState) == Writes && effects(Opcode::SetStateAt) == Writes);
            // A stack's entries are found from its top, which is guest state.
            BJIT_CHECK(effects(Opcode::GetStateFromTop) == Reads);
            for (const Opcode changing : { Opcode::SetStateFromTop, Opcode::PushState, Opcode::PopState, Opcode::HoldState })
            {
                BJIT_CHECK(effects(changing) == (Reads | Writes));
            }
            for (const Opcode accessing : { Opcode::Load, Opcode::Store, Opcode::AtomicRMW, Opcode::CmpXchg })
            {
                BJIT_CHECK(effects(accessing) == Memory);
            }
            // Every terminator leaves, and six operations that are none may: the divisions
            // at a divide error, a faultif and an exitif.
            std::size_t leaving = 0;
            for (const OpcodeInfo& known : OpcodeTable)
            {
                BJIT_CHECK(!known.Terminator || effects(known.Code) == Leaves);
                leaving += !known.Terminator && has(effects(known.Code), Effect::Leaves) ? 1 : 0;
            }
            BJIT_CHECK(leaving == 6);
            for (const Opcode leaver : { Opcode::DivUnsigned, Opcode::DivSigned, Opcode::RemUnsigned, Opcode::RemSigned, Opcode::FaultIf, Opcode::ExitIf })
            {
                BJIT_CHECK(effects(leaver) == Leaves);
            }
        });

        const TestCase s_Exits("bIL's exits and faults end blocks where they say", []
        {
            State state{};
            BlockExit exit = run(state, [](Builder& b, const TestLayout&)
            {
                b.setSource(0x1004);
                b.binary(Opcode::DivUnsigned, b.constant(Type::I32, 1), b.constant(Type::I32, 0));
                b.setSource(0x1006);
                b.stop(StopReason::UnsupportedInstruction);
            });
            BJIT_CHECK(exit.Kind == ExitKind::Stop && exit.Reason == StopReason::Fault && exit.Fault == FaultKind::Arithmetic && exit.Source == 0x1004);
            exit = run(state, [](Builder& b, const TestLayout&)
            {
                b.binary(Opcode::DivSigned, b.constant(Type::I32, 0x80000000), b.constant(Type::I32, 0xFFFFFFFF));
                b.jump(0);
            });
            BJIT_CHECK(exit.Kind == ExitKind::Stop && exit.Fault == FaultKind::Arithmetic);
            exit = run(state, [](Builder& b, const TestLayout&)
            {
                b.faultIf(b.constant(Type::I1, 0), FaultKind::Arithmetic);
                b.setSource(0x1010);
                b.stop(StopReason::UnsupportedInstruction);
            });
            BJIT_CHECK(exit.Kind == ExitKind::Stop && exit.Reason == StopReason::UnsupportedInstruction && exit.Source == 0x1010);
            exit = run(state, [](Builder& b, const TestLayout&)
            {
                b.callIndirect(b.constant(Type::I32, 0x4000), 0x1005);
            });
            BJIT_CHECK(exit.Kind == ExitKind::Call && exit.Target == 0x4000 && exit.Next == 0x1005);
            exit = run(state, [](Builder& b, const TestLayout&)
            {
                b.returnTo(b.select(b.constant(Type::I1, 0), b.constant(Type::I32, 1), b.constant(Type::I32, 0x5000)));
            });
            BJIT_CHECK(exit.Kind == ExitKind::Return && exit.Target == 0x5000);
        });

        const TestCase s_Memory("bIL's loads, stores and atomics reach guest memory", []
        {
            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            constexpr Address Buffer = SyntheticXBE::DataAddress + 0x100;
            store<std::uint32_t>(Buffer, 0x10);
            store<std::uint32_t>(Buffer + 4, 0x55);
            State state{};
            state.R[0] = Buffer;
            run(state, [](Builder& b, const TestLayout& l)
            {
                const Value address = b.getState(l.R[0]);
                const Value next = b.binary(Opcode::Add, address, b.constant(Type::I32, 4));
                // [Buffer + 8] = [Buffer] + 1, unaligned [Buffer + 13] = 0xBEEF
                const Value value = b.load(Type::I32, address, Ordering::Shared);
                b.store(b.binary(Opcode::Add, address, b.constant(Type::I32, 8)), b.binary(Opcode::Add, value, b.constant(Type::I32, 1)), Ordering::Shared);
                b.store(b.binary(Opcode::Add, address, b.constant(Type::I32, 13)), b.constant(Type::I16, 0xBEEF), Ordering::Local);
                // lock xadd [Buffer], 5; lock cmpxchg [Buffer + 4], 0x55 → 0x66
                b.setState(l.R[1], b.atomic(AtomicOperation::Add, address, b.constant(Type::I32, 5)));
                b.setState(l.R[2], b.compareExchange(next, b.constant(Type::I32, 0x55), b.constant(Type::I32, 0x66)));
                b.setState(l.R[3], b.compareExchange(next, b.constant(Type::I32, 0x55), b.constant(Type::I32, 0x77)));
                b.jump(0);
            });
            BJIT_CHECK(load<std::uint32_t>(Buffer) == 0x15);
            BJIT_CHECK(load<std::uint32_t>(Buffer + 4) == 0x66);
            BJIT_CHECK(load<std::uint32_t>(Buffer + 8) == 0x11);
            BJIT_CHECK(load<std::uint16_t>(Buffer + 13) == 0xBEEF);
            BJIT_CHECK(state.R[1] == 0x10);
            BJIT_CHECK(state.R[2] == 0x55);
            BJIT_CHECK(state.R[3] == 0x66);
        });
    }
}
