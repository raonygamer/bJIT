#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include "bil/Builder.hpp"
#include "bil/Interpreter.hpp"
#include "bil/Printer.hpp"
#include "bil/Verifier.hpp"

#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <print>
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
        };

        struct TestLayout
        {
            StateLayout Layout;
            std::uint32_t R[4];
            std::uint32_t C;
            std::uint32_t Z;
            std::uint32_t Stack;

            TestLayout()
            {
                for (std::uint32_t i = 0; i < 4; i++)
                {
                    R[i] = Layout.add(std::format("R{}", i), Type::I32, { static_cast<std::uint32_t>(offsetof(State, R) + i * 4), 0 });
                }
                C = Layout.add("C", Type::I1, { offsetof(State, Flags), 0 });
                Z = Layout.add("Z", Type::I1, { offsetof(State, Flags), 1 });
                Stack = Layout.addArray("S", Type::I64, 4, offsetof(State, Stack), 8);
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
