#include "BothWays.hpp"
#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include "bil/Builder.hpp"
#include "bil/Flags.hpp"
#include "bil/Interpreter.hpp"
#include "bil/Printer.hpp"
#include "bil/Verifier.hpp"
#include "execute/ExecutionStubTable.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lower/Allocation.hpp"
#include "lower/Block.hpp"
#include "lower/Boundary.hpp"
#include "lower/Builder.hpp"
#include "lower/Cover.hpp"
#include "lower/Expansion.hpp"
#include "lower/FloatControl.hpp"
#include "lower/Liveness.hpp"
#include "lower/Lowering.hpp"
#include "lower/Placement.hpp"
#include "lower/Printer.hpp"
#include "lower/RecordedExit.hpp"
#include "lower/Settle.hpp"
#include "lower/Verifier.hpp"
#include "lower/amd64/Encoder.hpp"
#include "lower/amd64/Form.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/HostFeatures.hpp"

#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <asmjit/x86.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <print>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The lowering's stages, each on blocks the tests build: see docs/lowering.md.
namespace bjit::tests
{
    namespace
    {
        using namespace lower;

        const bil::Instruction* handle(const bil::Instruction* instruction, bil::Frame&)
        {
            return instruction + 1;
        }

        constexpr GenericCall Handled{ .Run = &handle, .Immediate = 0, .Auxiliary = 0, .Source = 0x11000 };
        constexpr HostRegister EAX{ RegisterClass::General, 0 };
        constexpr HostRegister XMM0{ RegisterClass::Vector, 0 };

        Operand contextField(std::size_t offset, std::uint8_t size)
        {
            return memoryOperand(hostMemory(amd64::Context, static_cast<std::int32_t>(offset), size), Access::Read);
        }

        // One status flag of the guest's, as an i1.
        bil::Value flagOf(bil::Builder& b, bil::Flag flag)
        {
            return b.flagBit(b.getState(lift::slots::Status), flag);
        }

        // Replaces one status flag of the guest's with an i1, keeping the others.
        void setFlag(bil::Builder& b, bil::Flag flag, bil::Value value)
        {
            const bil::Value bits = b.emit(bil::Opcode::FlagsBits, bil::Type::I32, { b.getState(lift::slots::Status) });
            const bil::Value replaced = b.insert(bits, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, value), static_cast<std::uint32_t>(flag), 1);
            b.setState(lift::slots::Status, b.emit(bil::Opcode::FlagsFrom, bil::Type::Flags, { replaced }));
        }

        // What verify finds wrong with the block that build makes, or nothing.
        std::string violationOf(const std::function<void(Block&, Builder&)>& build)
        {
            Block block;
            Builder builder(block);
            build(block, builder);
            const auto verified = verify(block, amd64::host(false));
            return verified ? std::string() : verified.error().Reason;
        }

        // add eax, 4 at 0x11000, then a jump at 0x11003, which is watched: five operations.
        struct Sample
        {
            bil::Block Code{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::PreparedBlock Prepared;
            std::array<Marker, 2> Markers = { Marker{ .At = 0x11000, .Next = 0x11003, .Hooked = false, .Watched = false }, Marker{ .At = 0x11003, .Next = 0x11005, .Hooked = false, .Watched = true } };

            Sample()
            {
                bil::Builder b(Code);
                b.setSource(0x11000);
                const bil::Value eax = b.getState(lift::slots::EAX);
                const bil::Value four = b.constant(bil::Type::I32, 4);
                b.setState(lift::slots::EAX, b.binary(bil::Opcode::Add, eax, four));
                b.setSource(0x11003);
                b.jump(0x12000);
                auto prepared = bil::Interpreter::prepare(Code);
                BJIT_CHECK(prepared);
                if (prepared)
                {
                    Prepared = std::move(*prepared);
                }
            }

            CoverSource source() const
            {
                return { .Code = Code, .Prepared = Prepared, .Target = amd64::host(false) };
            }
        };

        // Whether the stubs carry the home's part in its register, as the boundary the
        // tests here cover by has it: every home's but the x87 stack's, which is in the
        // context at every edge without LoweringOptimization::Resident.
        bool isCarried(const Home& home)
        {
            return home.Register.Class != RegisterClass::FloatStack;
        }

        std::size_t carriedHomes(const Host& host)
        {
            return static_cast<std::size_t>(std::ranges::count_if(host.Homes, isCarried));
        }

        // Every optimization the process starts with but Homes: what the texts here
        // expect of a block's edges is the plain boundary's copies.
        // Without Resident and InPlace too: the plain boundary has the x87 stack in the
        // context.
        constexpr LoweringOptimizations PlainBoundary = DefaultLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Homes) & ~static_cast<LoweringOptimizations>(LoweringOptimization::Transitions) & ~static_cast<LoweringOptimizations>(LoweringOptimization::Resident) & ~static_cast<LoweringOptimizations>(LoweringOptimization::InPlace);
        // And without Registers too: what the texts expect of a placed block is the plain
        // placement's slots. AllocationTest has what Allocation leaves.
        constexpr LoweringOptimizations PlainPlaced = PlainBoundary & ~static_cast<LoweringOptimizations>(LoweringOptimization::Registers);

        std::size_t countOf(const Block& block, InstructionKind kind)
        {
            return static_cast<std::size_t>(std::ranges::count(block.Instructions, kind, &Instruction::Kind));
        }

        bool isStore(const Instruction& instruction)
        {
            return instruction.Kind == InstructionKind::Copy && instruction.Operands[0].Kind == OperandKind::Memory && instruction.Operands[1].Kind == OperandKind::Host;
        }

        bool isLoad(const Instruction& instruction)
        {
            return instruction.Kind == InstructionKind::Copy && instruction.Operands[0].Kind == OperandKind::Host && instruction.Operands[1].Kind == OperandKind::Memory;
        }

        const TestCase s_Prints("A lowered block prints as its instructions, a line each", []
        {
            Block block{ .Start = 0x11000, .Registers = {}, .Instructions = {}, .Markers = {}, .Calls = {} };
            Builder builder(block);
            builder.marker({ .At = 0x11000, .Next = 0x11002, .Hooked = true, .Watched = false });
            builder.copy(contextField(offsetof(ThreadContext, GPR), 4), hostOperand(EAX, Access::Read));
            const std::uint32_t left = builder.add(bil::Type::I32);
            const std::uint32_t sum = builder.add(bil::Type::I32);
            builder.call(Handled, left, {}, NoOperation);
            builder.exit(ExitCode::Recorded, ExitCondition::Ended);
            const std::array<std::uint32_t, 2> operands = { left, left };
            builder.call(Handled, sum, operands, NoOperation);
            builder.call(Handled, std::nullopt, std::array{ sum }, NoOperation);
            builder.exit(ExitCode::Recorded, ExitCondition::Always);
            BJIT_CHECK(verify(block, amd64::host(false)));
            constexpr std::string_view expected =
                "; 0x00011000 hooked\n"
                "  copy [r15+0x0]:4, rax\n"
                "  v0 = call\n"
                "  exit recorded if ended\n"
                "  v1 = call v0, v0\n"
                "  call v1\n"
                "  exit recorded\n";
            BJIT_CHECK(print(block, amd64::host(false)) == expected);
        });

        const TestCase s_PrintsLandings("A lowered block prints the guest's memory, the landing of what accesses it, and its labels", []
        {
            Block block;
            Builder builder(block);
            const std::uint32_t address = builder.add(bil::Type::I32);
            const std::uint32_t value = builder.add(bil::Type::I32);
            const std::uint32_t landing = builder.label();
            builder.call(Handled, address, {}, NoOperation);
            builder.host(amd64::codeOf(amd64::Code::Mov), 32, { virtualOperand(value, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) }, NoOperation, landing);
            builder.call(Handled, std::nullopt, std::array{ value }, NoOperation);
            builder.exit(ExitCode::Recorded, ExitCondition::Always);
            builder.bind(landing);
            builder.exit(ExitCode::Stopped, ExitCondition::Always);
            BJIT_CHECK(verify(block, amd64::host(false)));
            constexpr std::string_view expected =
                "  v0 = call\n"
                "  mov.32 v1, guest[v0]:4 faults L0\n"
                "  call v1\n"
                "  exit recorded\n"
                "L0:\n"
                "  exit stopped\n";
            BJIT_CHECK(print(block, amd64::host(false)) == expected);
        });

        const TestCase s_Verifies("The lowering's verifier names what a block breaks", []
        {
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }).empty());
            BJIT_CHECK(violationOf([](Block&, Builder&)
            {
            }) == "the block does not end with an exit always taken");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Ended);
            }) == "the block does not end with an exit always taken");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "an exit as recorded has no call before it to record it");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "instructions follow an exit always taken");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.marker({});
                builder.exit(ExitCode::Recorded, ExitCondition::Ended);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "an exit taken where a call ended the block follows no call");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.call(Handled, std::nullopt, std::array{ value }, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "v0 is read before it is written");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, 3, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "v3 is not in the block");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call({}, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "a call has no handler");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.copy(hostOperand(XMM0, Access::Write), hostOperand(EAX, Access::Read));
            }) == "a copy is between registers of two classes");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.copy(contextField(0, 4), contextField(4, 4));
            }) == "a copy has no register");
            BJIT_CHECK(violationOf([](Block& block, Builder& builder)
            {
                builder.marker({});
                block.Instructions.back().Detail = 7;
            }) == "marker 7 is not in the block");
        });

        const TestCase s_Covers("Cover takes every operation by the generic form, in bIL's order, between the boundary's copies", []
        {
            const Sample sample;
            const Host& host = amd64::host(false);
            const auto covered = cover(sample.source(), sample.Markers, boundary(host), {});
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            const Block& code = covered->Code;
            BJIT_CHECK(verify(code, host));
            BJIT_CHECK(covered->GenericForms == 5);
            BJIT_CHECK(code.Calls.size() == 5 && countOf(code, InstructionKind::Call) == 5);
            // The status flags the block is entered with, and their bits, read to be
            // stored before the first call; a register each for the slot read, the constant
            // and the sum.
            BJIT_CHECK(code.Registers.size() == 5);
            // Each call hands its operation to the handler the interpreter prepared for it.
            for (std::size_t i = 0; i < code.Calls.size(); i++)
            {
                BJIT_CHECK(code.Calls[i].Run == sample.Prepared.Instructions[i].Run && code.Calls[i].Source == sample.Code.Operations[i].Source);
            }
            // The homes stored at entry, after the flags the block is entered with; loaded
            // before the watched instruction; and stored again after it. The flags are none
            // of them: Cover keeps the status flags as a flags register.
            const std::size_t homes = carriedHomes(host);
            BJIT_CHECK(code.Instructions.size() > homes + 1 && code.Instructions.front().Kind == InstructionKind::Host && code.Instructions.front().Code == host.EnterFlags && std::all_of(code.Instructions.begin() + 1, code.Instructions.begin() + 1 + static_cast<std::ptrdiff_t>(homes), isStore));
            BJIT_CHECK(std::ranges::none_of(host.Homes, [](const Home& home)
            {
                return home.Register.Class == RegisterClass::Flags;
            }));
            const auto watched = std::ranges::find_if(code.Instructions, [&](const Instruction& instruction)
            {
                return instruction.Kind == InstructionKind::Marker && code.Markers[instruction.Detail].Watched;
            });
            BJIT_CHECK(watched != code.Instructions.end());
            if (watched == code.Instructions.end())
            {
                return;
            }
            const auto distance = static_cast<std::size_t>(watched - code.Instructions.begin());
            BJIT_CHECK(distance >= homes && std::all_of(watched - static_cast<std::ptrdiff_t>(homes), watched, isLoad));
            BJIT_CHECK(std::all_of(watched + 1, watched + 1 + static_cast<std::ptrdiff_t>(homes), isStore));
            // After the watched instruction's copies, only its jump: the terminator's call
            // and the exit always taken.
            BJIT_CHECK(code.Instructions.size() == distance + 1 + homes + 2);
            BJIT_CHECK(countOf(code, InstructionKind::Copy) == homes * 3 && countOf(code, InstructionKind::Marker) == 2);
        });

        const TestCase s_Chooses("Cover gives an operation to the cheapest form that takes it", []
        {
            const Sample sample;
            static constexpr Form Constant{
                .Name = "constant",
                .Cost = 1,
                .Matches = [](const CoverSource& source, std::uint32_t index)
            {
                return source.Code.Operations[index].Code == bil::Opcode::Const;
            },
                .Expand = [](const CoverSource& source, std::uint32_t index, CoverTarget& target)
            {
                const std::uint32_t result = target.Out.add(source.Code.Operations[index].DataType);
                target.RegisterOf[index] = result;
                target.Out.call(Handled, result, {}, index);
            }
            };
            FormTable forms{};
            forms[static_cast<std::size_t>(bil::Opcode::Const)] = std::span(&Constant, 1);
            // A form is asked only of its opcode's operations.
            forms[static_cast<std::size_t>(bil::Opcode::Add)] = std::span(&Constant, 1);
            const auto covered = cover(sample.source(), sample.Markers, boundary(amd64::host(false)), forms);
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code, amd64::host(false)));
            BJIT_CHECK(covered->GenericForms == 4);
            BJIT_CHECK(std::ranges::count(covered->Code.Calls, &handle, &GenericCall::Run) == 1);
            // A block whose operations were not all prepared is not covered.
            bil::PreparedBlock fewer = sample.Prepared;
            fewer.Instructions.pop_back();
            const auto failed = cover({ .Code = sample.Code, .Prepared = fewer, .Target = amd64::host(false) }, sample.Markers, boundary(amd64::host(false)), {});
            BJIT_CHECK(!failed && failed.error().Stage == "cover");
        });

        const TestCase s_WritesControls("FloatControl loads the host's control values before each call and the last exit", []
        {
            const Sample sample;
            const Host& host = amd64::host(false);
            auto covered = cover(sample.source(), sample.Markers, boundary(host), {});
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            Block& code = covered->Code;
            const std::size_t before = code.Instructions.size();
            writeControls(code, host);
            BJIT_CHECK(verify(code, host));
            // Two registers, for five calls and the exit always taken.
            BJIT_CHECK(code.Instructions.size() == before + 2 * 6);
            for (std::size_t i = 0; i < code.Instructions.size(); i++)
            {
                const Instruction& instruction = code.Instructions[i];
                const bool needs = instruction.Kind == InstructionKind::Call || (instruction.Kind == InstructionKind::Exit && instruction.Condition == ExitCondition::Always);
                if (!needs)
                {
                    continue;
                }
                BJIT_CHECK(i >= 2);
                const Instruction& vector = code.Instructions[i - 2];
                const Instruction& floating = code.Instructions[i - 1];
                BJIT_CHECK(isLoad(vector) && vector.Operands[0].Host == amd64::VectorControl && vector.Operands[1].Memory.Displacement == offsetof(ThreadContext, HostMXCSR));
                BJIT_CHECK(isLoad(floating) && floating.Operands[0].Host == amd64::FloatControl && floating.Operands[1].Memory.Displacement == offsetof(ThreadContext, HostFPUControl));
            }
        });

        const TestCase s_Lowers("The lowering's stages run in order, each leaving a block that holds", []
        {
            const Sample sample;
            Log log;
            std::vector<std::string> lines;
            log.set([&](LogCategory, std::string_view line)
            {
                lines.emplace_back(line);
            }, static_cast<LogCategories>(LogCategory::Lowering));
            const auto lowered = lower::lower(sample.source(), sample.Markers, {}, PlainPlaced, log, LoweringCheck::EveryStage, true);
            BJIT_CHECK(lowered);
            if (!lowered)
            {
                return;
            }
            BJIT_CHECK(verify(lowered->Code, amd64::host(false), BlockStage::Placed));
            BJIT_CHECK(lowered->GenericForms == 5);
            // Every virtual register in a spill slot of its own: the three of the sum, and
            // the status bits stored before the first call, read from the flags the block is
            // entered with, which still stand there.
            BJIT_CHECK(lowered->SlotCount == 5);
            BJIT_CHECK(verify(lowered->Code, amd64::host(false), BlockStage::Stacked));
            BJIT_CHECK(lowered->Stages.size() == 6 && lowered->Stages[0].Stage == "cover" && lowered->Stages[1].Stage == "schedule" && lowered->Stages[2].Stage == "settle" && lowered->Stages[3].Stage == "floatcontrol" && lowered->Stages[4].Stage == "placement" && lowered->Stages[5].Stage == "stacking");
            // The texts name each instruction's operation after it; a call's registers are
            // their slots once placed. With every operation a call, nothing is moved, and
            // with no x87 value, nothing stacked.
            BJIT_CHECK(lowered->Stages.size() == 6 && lowered->Stages[0].Text.find("v4 = call v1, v3    ; %2 = add.i32 %0, %1") != std::string::npos);
            BJIT_CHECK(lowered->Stages.size() == 6 && lowered->Stages[1].Text == lowered->Stages[0].Text);
            BJIT_CHECK(lowered->Stages.size() == 6 && lowered->Stages[4].Text.find("s4 = call s1, s3    ; %2 = add.i32 %0, %1") != std::string::npos);
            BJIT_CHECK(lowered->Stages.size() == 6 && lowered->Stages[5].Text == lowered->Stages[4].Text);
            if ((builtLogCategories() & static_cast<LogCategories>(LogCategory::Lowering)) != 0)
            {
                const std::vector<std::string> expected = {
                    "cover 0x00011000: 5 operations, 5 generic, 67 instructions",
                    "schedule 0x00011000: 67 groups, 0 moved",
                    "settle 0x00011000: 1 reads kept, 0 tested, 0 values made",
                    "floatcontrol 0x00011000: 12 control writes",
                    "placement 0x00011000: 5 registers, 5 slots, 4 copies",
                    "stacking 0x00011000: 0 stack instructions"
                };
                // The census after Cover's line: an operation the generic form took a line.
                constexpr std::string_view Census = "cover 0x00011000: generic ";
                const auto isCensus = [&](const std::string& line)
                {
                    return line.starts_with(Census);
                };
                BJIT_CHECK(std::ranges::count_if(lines, isCensus) == 5 && std::ranges::count(lines, std::string(Census) + "add.i32") == 1);
                BJIT_CHECK(lines.size() == expected.size() + 5 && std::all_of(lines.begin() + 1, lines.begin() + 6, isCensus));
                std::erase_if(lines, isCensus);
                BJIT_CHECK(lines == expected);
            }
        });

        const TestCase s_VerifiesHostInstructions("The lowering's verifier holds a host's instructions to the host's description", []
        {
            const std::uint16_t add = amd64::codeOf(amd64::Code::Add);
            const std::uint16_t mov = amd64::codeOf(amd64::Code::Mov);
            // What follows each: a call and the exit, for the block to end as one must.
            const auto ended = [](Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            };
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
                builder.host(add, 32, { virtualOperand(value, Access::ReadWrite), contextField(0, 4) });
                builder.host(mov, 8, { memoryOperand(hostMemory(amd64::Context, 0, 1), Access::Write), virtualOperand(value, Access::Read) });
                ended(builder);
            }).empty());
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                builder.host(amd64::codeOf(amd64::Code::Count), 32, {});
                ended(builder);
            }) == std::format("amd64 has no instruction {}", amd64::CodeCount));
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write) });
                ended(builder);
            }) == "mov has 1 operands, not 2");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 24, { virtualOperand(value, Access::Write), immediateOperand(4) });
                ended(builder);
            }) == "mov is of 24 bits");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
                builder.host(add, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
                ended(builder);
            }) == "add's operand 0 is not accessed as the instruction does");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(add, 32, { virtualOperand(value, Access::ReadWrite), immediateOperand(4) });
                ended(builder);
            }) == "v0 is read before it is written");
            // A write of fewer than 32 bits would leave the register's other bits.
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I8);
                builder.host(mov, 8, { virtualOperand(value, Access::Write), immediateOperand(4) });
                ended(builder);
            }) == "mov writes 8 bits of a register, and leaves the rest");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                builder.host(mov, 32, { hostOperand(EAX, Access::Write), slotOperand(0, Access::Read) });
                ended(builder);
            }) == "operand 1 is a spill slot before placement");
            // An operand is of a kind its instruction takes there, and one is in memory at
            // most.
            const std::uint16_t movzx = amd64::codeOf(amd64::Code::MovZeroExtend);
            const std::uint16_t shl = amd64::codeOf(amd64::Code::ShiftLeft);
            const Operand byte = memoryOperand(hostMemory(amd64::Context, 0, 1), Access::Write);
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
                builder.host(movzx, 8, { byte, virtualOperand(value, Access::Read) });
                ended(builder);
            }) == "movzx's operand 0 is of a kind the instruction does not take there");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
                builder.host(shl, 32, { virtualOperand(value, Access::ReadWrite), virtualOperand(value, Access::Read) });
                ended(builder);
            }) == "shl's operand 1 is of a kind the instruction does not take there");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                builder.host(mov, 8, { byte, contextField(4, 1) });
                ended(builder);
            }) == "mov has two operands in memory");
            // A register of the block's that addresses memory is read there: written
            // before, and a general one.
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t address = builder.add(bil::Type::I64);
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 64, { virtualOperand(address, Access::Write), hostOperand(amd64::Context, Access::Read) });
                builder.host(mov, 32, { virtualOperand(value, Access::Write), memoryOperand(virtualMemory(address, 4, 4), Access::Read) });
                builder.host(mov, 32, { memoryOperand(virtualMemory(address, 8, 4), Access::Write), virtualOperand(value, Access::Read) });
                ended(builder);
            }).empty());
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t address = builder.add(bil::Type::I64);
                builder.host(mov, 32, { memoryOperand(virtualMemory(address, 0, 4), Access::Write), immediateOperand(4) });
                ended(builder);
            }) == "v0 is read before it is written");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                builder.host(mov, 32, { memoryOperand(virtualMemory(2, 0, 4), Access::Write), immediateOperand(4) });
                ended(builder);
            }) == "v2 is not in the block");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t address = builder.add(bil::Type::V128);
                builder.copy(virtualOperand(address, Access::Write), hostOperand(XMM0, Access::Read));
                builder.host(mov, 32, { memoryOperand(virtualMemory(address, 0, 4), Access::Write), immediateOperand(4) });
                ended(builder);
            }) == "v0 addresses memory, and is not a general register");
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t address = builder.add(bil::Type::I64);
                builder.host(mov, 64, { virtualOperand(address, Access::Write), hostOperand(amd64::Context, Access::Read) });
                builder.copy(hostOperand(EAX, Access::Write), memoryOperand(virtualMemory(address, 0, 4), Access::Read));
                ended(builder);
            }) == "a copy's memory is addressed by a register of the block's own");
            // Placed, a block has no virtual register left.
            Block block;
            Builder builder(block);
            const std::uint32_t value = builder.add(bil::Type::I32);
            builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
            ended(builder);
            BJIT_CHECK(verify(block, amd64::host(false)));
            const auto placed = verify(block, amd64::host(false), BlockStage::Placed);
            BJIT_CHECK(!placed && placed.error().Reason == "v0 has no place");
        });

        const TestCase s_VerifiesLandings("The lowering's verifier holds an access to the guest's memory to a landing after it", []
        {
            const std::uint16_t mov = amd64::codeOf(amd64::Code::Mov);
            // An address, what access makes of it and the label it is given, then the
            // block's exit, and after it what landed makes of the label.
            const auto violationWith = [&](bil::Type addressType, const std::function<void(Builder&, std::uint32_t, std::uint32_t)>& access, const std::function<void(Builder&, std::uint32_t)>& landed)
            {
                return violationOf([&](Block&, Builder& builder)
                {
                    const std::uint32_t address = builder.add(addressType);
                    const std::uint32_t landing = builder.label();
                    builder.call(Handled, address, {}, NoOperation);
                    access(builder, address, landing);
                    builder.call(Handled, std::nullopt, {}, NoOperation);
                    builder.exit(ExitCode::Recorded, ExitCondition::Always);
                    landed(builder, landing);
                });
            };
            const auto load = [&](Builder& builder, std::uint32_t address, std::uint32_t landing)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) }, NoOperation, landing);
            };
            const auto stops = [](Builder& builder, std::uint32_t landing)
            {
                builder.bind(landing);
                builder.exit(ExitCode::Stopped, ExitCondition::Always);
            };
            BJIT_CHECK(violationWith(bil::Type::I32, load, stops).empty());
            // Two accesses may name the one landing.
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t address, std::uint32_t landing)
            {
                load(builder, address, landing);
                load(builder, address, landing);
            }, stops)
                           .empty());
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t address, std::uint32_t)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) });
            }, stops) == "mov accesses the guest's memory and names no landing");
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t, std::uint32_t landing)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) }, NoOperation, landing);
            }, stops) == "mov names a landing and accesses none of the guest's memory");
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t address, std::uint32_t)
            {
                load(builder, address, 7);
            }, stops) == "L7 is not in the block");
            BJIT_CHECK(violationWith(bil::Type::I64, load, stops) == "v0 addresses the guest's memory, and is not an i32");
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t address, std::uint32_t landing)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), memoryOperand(guestMemory(address, 4, 4, 4), Access::Read) }, NoOperation, landing);
            }, stops) == "mov's operand 1 is the guest's memory at a scale of 4 bits");
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t address, std::uint32_t)
            {
                builder.copy(hostOperand(EAX, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read));
            }, stops) == "a copy's memory is addressed by a register of the block's own");
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t, std::uint32_t)
            {
                Memory memory = hostMemory(EAX, 0, 4);
                memory.Guest = true;
                builder.copy(hostOperand(EAX, Access::Write), memoryOperand(memory, Access::Read));
            }, stops) == "a copy is of the guest's memory");
            // A landing is after what names it, bound once, and reached.
            BJIT_CHECK(violationWith(bil::Type::I32, [&](Builder& builder, std::uint32_t address, std::uint32_t landing)
            {
                builder.bind(landing);
                load(builder, address, landing);
            }, [](Builder&, std::uint32_t)
            {
            }) == "mov's landing L0 is before it");
            BJIT_CHECK(violationWith(bil::Type::I32, load, [&](Builder& builder, std::uint32_t landing)
            {
                builder.bind(landing);
                builder.bind(landing);
                builder.exit(ExitCode::Stopped, ExitCondition::Always);
            }) == "L0 is bound twice");
            BJIT_CHECK(violationWith(bil::Type::I32, load, [](Builder&, std::uint32_t)
            {
            }) == "L0 is named and not bound");
            BJIT_CHECK(violationWith(bil::Type::I32, [](Builder&, std::uint32_t, std::uint32_t)
            {
            }, stops) == "nothing goes to L0");
            BJIT_CHECK(violationWith(bil::Type::I32, load, [](Builder& builder, std::uint32_t landing)
            {
                builder.bind(landing);
                builder.exit(ExitCode::Stopped, ExitCondition::Ended);
                builder.exit(ExitCode::Stopped, ExitCondition::Always);
            }) == "an exit with the stop the thread's is not always taken");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Linked, ExitCondition::Ended, NoOperation, 0x12000);
                builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            }) == "an exit by a linked jump is not always taken");
            // At a landing, a register is written only if it is wherever the landing is
            // gone to from: the value an access that faulted would have loaded is not.
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t address = builder.add(bil::Type::I32);
                const std::uint32_t value = builder.add(bil::Type::I32);
                const std::uint32_t landing = builder.label();
                builder.call(Handled, address, {}, NoOperation);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) }, NoOperation, landing);
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
                builder.bind(landing);
                builder.call(Handled, std::nullopt, std::array{ value }, NoOperation);
                builder.exit(ExitCode::Stopped, ExitCondition::Always);
            }) == "v1 is read before it is written");
        });

        const TestCase s_VerifiesFlags("The lowering's verifier lets an instruction read the flags only as a host instruction left them", []
        {
            const std::uint16_t mov = amd64::codeOf(amd64::Code::Mov);
            const std::uint16_t compare = amd64::codeOf(amd64::Code::Compare);
            const std::uint16_t set = amd64::codeOf(amd64::Code::Set);
            const std::uint8_t equal = amd64::conditionOf(amd64::Condition::Equal);
            constexpr std::string_view Lost = "sete reads flags that no instruction of the host's left";
            // A zeroed register and a comparison, what between leaves, and the byte set.
            const auto violationAfter = [&](const std::function<void(Builder&)>& between)
            {
                return violationOf([&](Block&, Builder& builder)
                {
                    const std::uint32_t value = builder.add(bil::Type::I1);
                    builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                    builder.host(compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                    between(builder);
                    // Of 8 bits, but read too: the rest of the register is as mov left it.
                    builder.conditional(set, equal, 8, { virtualOperand(value, Access::ReadWrite) });
                    builder.call(Handled, std::nullopt, {}, NoOperation);
                    builder.exit(ExitCode::Recorded, ExitCondition::Always);
                });
            };
            BJIT_CHECK(violationAfter([](Builder&)
            {
            }).empty());
            // A mov leaves the flags, and so does a copy that is not of them.
            BJIT_CHECK(violationAfter([&](Builder& builder)
            {
                builder.host(mov, 32, { hostOperand(EAX, Access::Write), immediateOperand(1) });
                builder.copy(contextField(0, 4), hostOperand(EAX, Access::Read));
            }).empty());
            BJIT_CHECK(violationAfter([](Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
            }) == Lost);
            BJIT_CHECK(violationAfter([](Builder& builder)
            {
                builder.marker({ .Hooked = true });
            }) == Lost);
            BJIT_CHECK(violationAfter([](Builder& builder)
            {
                builder.marker({ .Watched = true });
            }) == Lost);
            // A plain marker stores its address at most, which leaves them.
            BJIT_CHECK(violationAfter([](Builder& builder)
            {
                builder.marker({});
            }).empty());
            BJIT_CHECK(violationAfter([](Builder& builder)
            {
                builder.copy(hostOperand(amd64::Flags, Access::Write), contextField(offsetof(ThreadContext, EFLAGS), 8));
            }) == Lost);
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I1);
                builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                builder.conditional(set, equal, 8, { virtualOperand(value, Access::ReadWrite) });
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == Lost);
            // The condition it reads them by is one of the host's, and only a conditional
            // instruction has one.
            const auto violationBy = [&](std::uint16_t code, std::uint8_t condition)
            {
                return violationOf([&](Block&, Builder& builder)
                {
                    const std::uint32_t value = builder.add(bil::Type::I1);
                    builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                    builder.host(compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                    builder.conditional(code, condition, code == mov ? 32 : 8, { virtualOperand(value, code == mov ? Access::Write : Access::ReadWrite), immediateOperand(0) });
                    builder.call(Handled, std::nullopt, {}, NoOperation);
                    builder.exit(ExitCode::Recorded, ExitCondition::Always);
                });
            };
            BJIT_CHECK(violationBy(set, static_cast<std::uint8_t>(amd64::ConditionCount)) == "set reads the flags by condition 16, which amd64 has none of");
            BJIT_CHECK(violationBy(mov, equal) == "mov has a condition, and reads the flags by none");
            // Each condition's name ends its instruction's.
            Block named;
            Builder builder(named);
            const std::uint32_t value = builder.add(bil::Type::I1);
            for (std::uint8_t condition = 0; condition < amd64::ConditionCount; condition++)
            {
                builder.conditional(set, condition, 8, { virtualOperand(value, Access::ReadWrite) });
            }
            BJIT_CHECK(print(named, amd64::host(false)) == "  seto.8 v0\n  setno.8 v0\n  setb.8 v0\n  setnb.8 v0\n  sete.8 v0\n  setne.8 v0\n  setbe.8 v0\n  seta.8 v0\n  sets.8 v0\n  setns.8 v0\n  setp.8 v0\n  setnp.8 v0\n  setl.8 v0\n  setnl.8 v0\n  setle.8 v0\n  setg.8 v0\n");
        });

        const TestCase s_VerifiesJumps("The lowering's verifier holds an instruction that jumps to a label after it, of its own kind", []
        {
            const std::uint16_t mov = amd64::codeOf(amd64::Code::Mov);
            const std::uint16_t test = amd64::codeOf(amd64::Code::Test);
            const std::uint16_t jump = amd64::codeOf(amd64::Code::JumpIf);
            const std::uint8_t equal = amd64::conditionOf(amd64::Condition::Equal);
            // A zeroed register tested, what jumps makes of it and a label, the block's
            // exit, and after it what landed makes of the label.
            const auto violationWith = [&](const std::function<void(Builder&, std::uint32_t, std::uint32_t)>& jumps, const std::function<void(Builder&, std::uint32_t, std::uint32_t)>& landed)
            {
                return violationOf([&](Block&, Builder& builder)
                {
                    const std::uint32_t value = builder.add(bil::Type::I1);
                    const std::uint32_t label = builder.label();
                    builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                    builder.host(test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                    jumps(builder, value, label);
                    builder.call(Handled, std::nullopt, {}, NoOperation);
                    builder.exit(ExitCode::Recorded, ExitCondition::Always);
                    landed(builder, value, label);
                });
            };
            const auto jumpsThere = [&](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                builder.conditional(jump, equal, 0, { labelOperand(label) });
            };
            const auto leaves = [](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                builder.bind(label);
                builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            };
            BJIT_CHECK(violationWith(jumpsThere, leaves).empty());
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                builder.conditional(jump, equal, 32, { labelOperand(label) });
            }, leaves) == "je is of 32 bits, and has nothing of bits");
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t, std::uint32_t)
            {
                builder.conditional(jump, equal, 0, { labelOperand(7) });
            }, leaves) == "L7 is not in the block");
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t value, std::uint32_t label)
            {
                builder.bind(label);
                builder.host(test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                builder.conditional(jump, equal, 0, { labelOperand(label) });
            }, [](Builder&, std::uint32_t, std::uint32_t)
            {
            }) == "je goes to L0, which is before it");
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t value, std::uint32_t)
            {
                builder.conditional(jump, equal, 32, { virtualOperand(value, Access::Read) });
            }, leaves) == "je's operand 0 is of a kind the instruction does not take there");
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t value, std::uint32_t label)
            {
                builder.host(mov, 32, { virtualOperand(value, Access::Write), labelOperand(label) });
            }, leaves) == "mov's operand 1 is a label, which the instruction does not go to");
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                builder.copy(hostOperand(EAX, Access::Write), labelOperand(label));
            }, leaves) == "a copy has a label");
            // The flags it reads are an instruction's.
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                builder.marker({ .Hooked = true });
                builder.conditional(jump, equal, 0, { labelOperand(label) });
            }, leaves) == "je reads flags that no instruction of the host's left");
            BJIT_CHECK(violationWith(jumpsThere, [](Builder&, std::uint32_t, std::uint32_t)
            {
            }) == "L0 is named and not bound");
            // At its label, a register is written only if it was where the jump is.
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                jumpsThere(builder, 0, label);
                const std::uint32_t later = builder.add(bil::Type::I32);
                builder.host(mov, 32, { virtualOperand(later, Access::Write), immediateOperand(4) });
            }, [&](Builder& builder, std::uint32_t, std::uint32_t label)
            {
                builder.bind(label);
                builder.call(Handled, std::nullopt, std::array{ std::uint32_t{ 1 } }, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "v1 is read before it is written");
            // It prints as its name and its label.
            Block block;
            Builder builder(block);
            const std::uint32_t value = builder.add(bil::Type::I1);
            const std::uint32_t label = builder.label();
            builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
            builder.host(test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
            jumpsThere(builder, value, label);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            leaves(builder, value, label);
            BJIT_CHECK(verify(block, amd64::host(false)));
            constexpr std::string_view expected =
                "  mov.32 v0, 0x0\n"
                "  test.32 v0, v0\n"
                "  je L0\n"
                "  exit linked 0x00012000\n"
                "L0:\n"
                "  exit linked 0x00012000\n";
            BJIT_CHECK(print(block, amd64::host(false)) == expected);
        });

        // How a block ends where it jumps to target: the homes loaded from the context, in
        // the reverse of their order, the flags last, then the linked exit.
        std::string homesLoaded()
        {
            const Host& host = amd64::host(false);
            std::string text;
            for (std::size_t i = host.Homes.size(); i-- > 0;)
            {
                const Home& home = host.Homes[i];
                if (!isCarried(home))
                {
                    continue;
                }
                text += std::format("  copy {}, [r15{:+#x}]:{}\n", host.RegisterName(home.Register), static_cast<std::int32_t>(home.Offset), home.Size);
            }
            return text;
        }

        // The guest's status flags, which a linked or an indirect exit leaves in the host's:
        // the flags register that is them read whole by the exit.
        std::string leaving(std::uint32_t flags)
        {
            return std::format("  leaveflags by f{}\n", flags);
        }

        // Where the context alone has them: loaded into a flags register by value, their
        // other bits clear.
        std::string statusLoaded(std::uint32_t value, std::uint32_t flags)
        {
            return std::format("  mov.32 v{0}, [r15+0x24]:4\n  and.32 v{0}, 0x8d5\n  f{1} = writeflags.64 v{0}\n", value, flags);
        }

        // Where they are a flags register, stored to the context by value: their status bits,
        // the context's others kept.
        std::string statusStored(std::uint32_t value, std::uint32_t flags)
        {
            return std::format("  readflags.64 v{0} by f{1}\n  and.32 v{0}, 0x8d5\n  and.32 [r15+0x24]:4, -0x8d6\n  or.32 [r15+0x24]:4, v{0}\n", value, flags);
        }

        // The status flags as the exit leaves them: status, what brings them to the host's
        // and reads them, after the homes are loaded.
        std::string linkedExit(Address target, std::string_view status)
        {
            return homesLoaded() + std::string(status) + std::format("  exit linked 0x{:08X}\n", target);
        }

        // And where it goes to the address its register address holds: copied to the
        // host's register for it before the homes are loaded, the status flags in a
        // register before that, loaded where they are not.
        std::string indirectExit(std::uint32_t address, std::string_view loaded, std::uint32_t flags)
        {
            return std::string(loaded) + std::format("  copy r14, v{}\n", address) + homesLoaded() + leaving(flags) + "  exit indirect\n";
        }

        const TestCase s_CoversWithForms("Cover takes the operations amd64 has forms of by them, and the rest by the generic form", []
        {
            const Sample sample;
            const auto covered = cover(sample.source(), sample.Markers, boundary(amd64::host(false)), amd64::forms());
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code, amd64::host(false)));
            // Nothing is left to a handler: the jump is a linked exit.
            BJIT_CHECK(covered->GenericForms == 0 && covered->Code.Calls.empty());
            const std::string text = print(covered->Code, amd64::host(false));
            // f0 is the status flags the block is entered with, which the add leaves, a
            // LEA: they are stored before the watched instruction, which may see them, and
            // loaded for the exit after it.
            const std::string expected = "  mov.32 v1, [r15+0x0]:4\n"
                                         "  mov.32 v2, 0x4\n"
                                         "  lea.32 v3, v1, v2\n"
                                         "  mov.32 [r15+0x0]:4, v3\n" +
                                         statusStored(4, 0);
            BJIT_CHECK(text.starts_with("  f0 = enterflags\n"));
            BJIT_CHECK(text.find(expected) != std::string::npos);
            BJIT_CHECK(text.ends_with(linkedExit(0x12000, statusLoaded(6, 5) + leaving(5))));
        });

        const TestCase s_Places("Placement gives every virtual register a spill slot, and an instruction's operands the host's temporaries", []
        {
            const Sample sample;
            const auto covered = cover(sample.source(), {}, boundary(amd64::host(false)), amd64::forms());
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            // Settled first: the add, a LEA, leaves the status flags the exit reads.
            const auto settled = settle(covered->Code, amd64::host(false), true);
            BJIT_CHECK(settled);
            if (!settled)
            {
                return;
            }
            const auto placed = place(settled->Code, amd64::host(false));
            BJIT_CHECK(placed);
            if (!placed)
            {
                return;
            }
            BJIT_CHECK(verify(placed->Code, amd64::host(false), BlockStage::Placed));
            BJIT_CHECK(placed->SlotCount == 4);
            // Read operands loaded before their instruction, each into a temporary of its
            // own, and written ones stored after it.
            constexpr std::string_view expected =
                "  mov.32 r8, [r15+0x0]:4\n"
                "  copy s1, r8\n"
                "  mov.32 r8, 0x4\n"
                "  copy s2, r8\n"
                "  copy r11, s1\n"
                "  copy r12, s2\n"
                "  lea.32 r8, r11, r12\n"
                "  copy s3, r8\n"
                "  copy r8, s3\n"
                "  mov.32 [r15+0x0]:4, r8\n";
            const std::string text = print(placed->Code, amd64::host(false));
            // The homes' loads and the linked exit are as Cover left them.
            BJIT_CHECK(text.ends_with(std::string(expected) + linkedExit(0x12000, leaving(0))));
            // A host without temporaries places no instruction of its own.
            Host bare = amd64::host(false);
            bare.Temporaries = {};
            const auto failed = place(covered->Code, bare);
            BJIT_CHECK(!failed && failed.error().Stage == "placement");
            // A register that addresses memory is loaded into a temporary as one read is,
            // and not stored after; one that is an operand too has the one temporary.
            Block addressed;
            Builder builder(addressed);
            const std::uint16_t mov = amd64::codeOf(amd64::Code::Mov);
            const std::uint32_t address = builder.add(bil::Type::I64);
            const std::uint32_t value = builder.add(bil::Type::I32);
            builder.host(mov, 64, { virtualOperand(address, Access::Write), hostOperand(amd64::Context, Access::Read) });
            builder.host(mov, 32, { virtualOperand(value, Access::Write), memoryOperand(virtualMemory(address, 4, 4), Access::Read) });
            builder.host(mov, 64, { memoryOperand(virtualMemory(address, 8, 8), Access::Write), virtualOperand(address, Access::Read) });
            builder.call(Handled, std::nullopt, {}, NoOperation);
            builder.exit(ExitCode::Recorded, ExitCondition::Always);
            const auto through = place(addressed, amd64::host(false));
            BJIT_CHECK(through);
            if (!through)
            {
                return;
            }
            BJIT_CHECK(verify(through->Code, amd64::host(false), BlockStage::Placed));
            constexpr std::string_view addressedExpected =
                "  mov.64 r8, r15\n"
                "  copy s0, r8\n"
                "  copy r11, s0\n"
                "  mov.32 r8, [r11+0x4]:4\n"
                "  copy s1, r8\n"
                "  copy r8, s0\n"
                "  mov.64 [r8+0x8]:8, r8\n"
                "  call\n"
                "  exit recorded\n";
            BJIT_CHECK(print(through->Code, amd64::host(false)) == addressedExpected);
        });

        const TestCase s_Stacks("Stacking pushes the x87 values an instruction reads from their slots, in their order, and pops the one it writes into its own", []
        {
            const Host& host = amd64::host(false);
            Block block;
            Builder builder(block);
            const std::uint32_t left = builder.add(bil::Type::F80);
            const std::uint32_t right = builder.add(bil::Type::F80);
            const std::uint32_t made = builder.add(bil::Type::F80);
            builder.call(Handled, left, {}, NoOperation);
            builder.call(Handled, right, {}, NoOperation);
            builder.host(amd64::codeOf(amd64::Code::SubtractFloat), 80, { virtualOperand(made, Access::Write), virtualOperand(left, Access::Read), virtualOperand(right, Access::Read) });
            const std::array<std::uint32_t, 1> read = { made };
            builder.call(Handled, std::nullopt, read, NoOperation);
            builder.exit(ExitCode::Recorded, ExitCondition::Always);
            BJIT_CHECK(verify(block, host, BlockStage::Covered));
            constexpr std::string_view expected =
                "  s0 = call\n"
                "  s1 = call\n"
                "  fld.80 s0\n"
                "  fld.80 s1\n"
                "  fsubp\n"
                "  fstp.80 s2\n"
                "  call s2\n"
                "  exit recorded\n";
            // An x87 value is in its slot however the block is placed, the instruction's
            // operand there until the block is stacked.
            auto plain = place(block, host);
            auto allocated = allocate(block, host, liveness(block, host));
            BJIT_CHECK(plain && allocated);
            if (!plain || !allocated)
            {
                return;
            }
            for (Block* placed : { &plain->Code, &allocated->Code })
            {
                BJIT_CHECK(verify(*placed, host, BlockStage::Placed));
                BJIT_CHECK(print(*placed, host).find("  subf80.80 s2, s0, s1\n") != std::string::npos);
                const auto unstacked = verify(*placed, host, BlockStage::Stacked);
                BJIT_CHECK(!unstacked && unstacked.error().Instruction == 2);
                std::uint32_t slots = 3;
                host.Stack(*placed, slots, false, false);
                // No slot of Stacking's own: the stack exchanges no integer here.
                BJIT_CHECK(slots == 3);
                BJIT_CHECK(verify(*placed, host, BlockStage::Stacked));
                BJIT_CHECK(print(*placed, host) == expected);
            }

            // The verifier holds the stack's instructions to what the stack holds: one
            // takes no more off it than is there, and nothing is on it where the block
            // leaves.
            Block& stacked = plain->Code;
            const Instruction push = stacked.Instructions[2];
            stacked.Instructions.erase(stacked.Instructions.begin() + 3);
            const auto taken = verify(stacked, host, BlockStage::Stacked);
            BJIT_CHECK(!taken && taken.error().Instruction == 3);
            stacked.Instructions.insert(stacked.Instructions.begin() + 3, push);
            stacked.Instructions.insert(stacked.Instructions.begin() + 3, push);
            const auto kept = verify(stacked, host, BlockStage::Stacked);
            BJIT_CHECK(!kept && kept.error().Instruction == 7);
            // And to the stack's registers: a ninth value has none.
            stacked.Instructions.erase(stacked.Instructions.begin() + 3);
            stacked.Instructions.insert(stacked.Instructions.begin() + 2, 7, push);
            const auto filled = verify(stacked, host, BlockStage::Stacked);
            BJIT_CHECK(!filled && filled.error().Instruction == 10);
        });

        const TestCase s_StacksKept("Stacking keeps an x87 value on the stack from the instruction that makes it to those that read it, and has it in its slot where a hook may run or a call reads it", []
        {
            using amd64::Code;
            const Host& host = amd64::host(false);
            // The difference of two values, its square, and across a marker the square's
            // root, which a call reads.
            const auto stackedWith = [&](bool hooked) -> std::optional<std::vector<Code>>
            {
                Block block;
                Builder builder(block);
                const std::uint32_t left = builder.add(bil::Type::F80);
                const std::uint32_t right = builder.add(bil::Type::F80);
                const std::uint32_t made = builder.add(bil::Type::F80);
                const std::uint32_t squared = builder.add(bil::Type::F80);
                const std::uint32_t root = builder.add(bil::Type::F80);
                builder.call(Handled, left, {}, NoOperation);
                builder.call(Handled, right, {}, NoOperation);
                builder.host(amd64::codeOf(Code::SubtractFloat), 80, { virtualOperand(made, Access::Write), virtualOperand(left, Access::Read), virtualOperand(right, Access::Read) });
                builder.host(amd64::codeOf(Code::MultiplyFloat), 80, { virtualOperand(squared, Access::Write), virtualOperand(made, Access::Read), virtualOperand(made, Access::Read) });
                builder.marker({ .At = 0x11002, .Next = 0x11004, .Hooked = hooked, .Watched = false, .Stored = false });
                builder.host(amd64::codeOf(Code::SquareRootFloat), 80, { virtualOperand(root, Access::Write), virtualOperand(squared, Access::Read) });
                const std::array<std::uint32_t, 1> read = { root };
                builder.call(Handled, std::nullopt, read, NoOperation);
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
                auto placed = place(block, host);
                if (!placed)
                {
                    return std::nullopt;
                }
                std::uint32_t slots = 5;
                host.Stack(placed->Code, slots, true, false);
                if (slots != 5 || !verify(placed->Code, host, BlockStage::Stacked))
                {
                    return std::nullopt;
                }
                std::vector<Code> codes;
                for (const Instruction& instruction : placed->Code.Instructions)
                {
                    if (instruction.Kind == InstructionKind::Host)
                    {
                        codes.push_back(static_cast<Code>(instruction.Code));
                    }
                }
                return codes;
            };
            // The difference is squared as two copies of its register, which the square
            // then takes; the root is made where the square is, and stored for the call.
            const std::vector<Code> through = { Code::PushFloat, Code::PushFloat, Code::SubtractStack, Code::CopyStack, Code::CopyStack, Code::MultiplyStack, Code::ReplaceStack, Code::SquareRootStack, Code::PopFloat };
            // With a hook at the marker, the square is in its slot there, and pushed
            // from it after.
            const std::vector<Code> emptied = { Code::PushFloat, Code::PushFloat, Code::SubtractStack, Code::CopyStack, Code::CopyStack, Code::MultiplyStack, Code::ReplaceStack, Code::PopFloat, Code::PushFloat, Code::SquareRootStack, Code::PopFloat };
            BJIT_CHECK(stackedWith(false) == through);
            BJIT_CHECK(stackedWith(true) == emptied);
        });

        // A state for BothWays, with what the stubs need of it as a thread's has it.
        ThreadContext startingState()
        {
            ThreadContext context{};
            context.EFLAGS = 0x202;
            context.MXCSR = 0x1F80;
            context.FPUControl = 0x37F;
            context.GPR[lift::slots::EAX] = 0x89ABCDEF;
            context.GPR[lift::slots::ECX] = 0x01234567;
            context.MM[0] = 0xFEDCBA9876543210;
            context.MM[1] = 0x0F1E2D3C4B5A6978;
            context.FPUTags = 0xA5;
            return context;
        }

        // The values the forms are run on, each cut to its type's bits: the ends of each
        // width, and bits above each.
        constexpr std::array<std::uint64_t, 10> ValueTable = { 0, 1, 0x7F, 0x80, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0x123456789ABCDEF0, 0x8000000000000000, 0xFFFFFFFFFFFFFFFF };

        constexpr std::uint64_t cut(std::uint64_t value, bil::Type type) noexcept
        {
            const unsigned width = bil::bitWidth(type);
            return width >= 64 ? value : value & ((std::uint64_t{ 1 } << width) - 1);
        }

        // Stores value where the state comparison sees all of it, and any bit a form left
        // above its type's: a zero extension copies the register whole.
        void keep(bil::Builder& b, bil::Value value, bil::Type type)
        {
            if (type == bil::Type::I64)
            {
                b.setState(lift::slots::MM, value);
                return;
            }
            if (type == bil::Type::I8)
            {
                b.setState(lift::slots::FPUTags, value);
            }
            if (type == bil::Type::I1)
            {
                setFlag(b, bil::Flag::ZF, value);
            }
            b.setState(lift::slots::EDX, type == bil::Type::I32 ? value : b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, value));
            b.setState(lift::slots::MM + 2, b.convert(bil::Opcode::ZeroExtend, bil::Type::I64, value));
        }

        // What the forms leave to a handler of the blocks below: nothing, the jump that ends
        // them a linked exit.
        constexpr std::uint32_t AllFormed = 0;

        // Whether the block build makes, ended by a jump, is bIL that holds and runs the
        // same both ways, with nothing left to a handler.
        bool formed(BothWays& both, const ThreadContext& start, const std::function<void(bil::Builder&)>& build)
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            build(b);
            b.jump(0x12000);
            return bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed);
        }

        constexpr std::array<bil::Type, 4> IntegerTable = { bil::Type::I8, bil::Type::I16, bil::Type::I32, bil::Type::I64 };
        constexpr std::array<bil::Type, 5> BitTable = { bil::Type::I1, bil::Type::I8, bil::Type::I16, bil::Type::I32, bil::Type::I64 };

        const TestCase s_FormsAgree("amd64's integer forms leave what the interpreter leaves, of every type they take", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            constexpr std::array<bil::Opcode, 6> BinaryTable = { bil::Opcode::Add, bil::Opcode::Sub, bil::Opcode::Mul, bil::Opcode::And, bil::Opcode::Or, bil::Opcode::Xor };
            // popcount's is of processors that count set bits: every amd64 one bJIT is run on.
            constexpr std::array<bil::Opcode, 3> UnaryTable = { bil::Opcode::Neg, bil::Opcode::Not, bil::Opcode::PopCount };
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const std::uint64_t left : ValueTable)
                {
                    for (const bil::Opcode code : UnaryTable)
                    {
                        failures += formed(both, start, [&](bil::Builder& b)
                        {
                            keep(b, b.unary(code, b.constant(type, cut(left, type))), type);
                        })
                                        ? 0
                                        : 1;
                    }
                    for (const std::uint64_t right : ValueTable)
                    {
                        for (const bil::Opcode code : BinaryTable)
                        {
                            failures += formed(both, start, [&](bil::Builder& b)
                            {
                                keep(b, b.binary(code, b.constant(type, cut(left, type)), b.constant(type, cut(right, type))), type);
                            })
                                            ? 0
                                            : 1;
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_ComparisonFormsAgree("amd64's comparison and select forms leave what the interpreter leaves, of every type they take", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            constexpr std::array<bil::Opcode, 2> EqualityTable = { bil::Opcode::Equal, bil::Opcode::NotEqual };
            constexpr std::array<bil::Opcode, 4> OrderTable = { bil::Opcode::LessUnsigned, bil::Opcode::LessEqualUnsigned, bil::Opcode::LessSigned, bil::Opcode::LessEqualSigned };
            std::uint32_t failures = 0;
            for (const bil::Type type : BitTable)
            {
                for (const std::uint64_t left : ValueTable)
                {
                    for (const std::uint64_t right : ValueTable)
                    {
                        const auto compared = [&](bil::Opcode code)
                        {
                            return formed(both, start, [&](bil::Builder& b)
                            {
                                keep(b, b.compare(code, b.constant(type, cut(left, type)), b.constant(type, cut(right, type))), bil::Type::I1);
                            });
                        };
                        failures += static_cast<std::uint32_t>(std::ranges::count(EqualityTable, false, compared));
                        if (type != bil::Type::I1)
                        {
                            failures += static_cast<std::uint32_t>(std::ranges::count(OrderTable, false, compared));
                        }
                        // Each of the two, by a condition clear and set.
                        for (const std::uint64_t condition : { 0, 1 })
                        {
                            failures += formed(both, start, [&](bil::Builder& b)
                            {
                                keep(b, b.select(b.constant(bil::Type::I1, condition), b.constant(type, cut(left, type)), b.constant(type, cut(right, type))), type);
                            })
                                            ? 0
                                            : 1;
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_CarryFormsAgree("amd64's carry and overflow forms leave what the interpreter leaves, with a carry in and without", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            constexpr std::array<bil::Opcode, 4> FlagTable = { bil::Opcode::AddCarry, bil::Opcode::AddOverflow, bil::Opcode::SubBorrow, bil::Opcode::SubOverflow };
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const std::uint64_t left : ValueTable)
                {
                    for (const std::uint64_t right : ValueTable)
                    {
                        for (const std::uint64_t carry : { 0, 1 })
                        {
                            failures += static_cast<std::uint32_t>(std::ranges::count(FlagTable, false, [&](bil::Opcode code)
                            {
                                return formed(both, start, [&](bil::Builder& b)
                                {
                                    keep(b, b.flag(code, b.constant(type, cut(left, type)), b.constant(type, cut(right, type)), b.constant(bil::Type::I1, carry)), bil::Type::I1);
                                });
                            }));
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_ShiftFormsAgree("amd64's sign-extension and constant-shift forms leave what the interpreter leaves, counts past the type's bits too", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            constexpr std::array<bil::Opcode, 5> ShiftTable = { bil::Opcode::ShiftLeft, bil::Opcode::ShiftRight, bil::Opcode::ShiftRightArithmetic, bil::Opcode::RotateLeft, bil::Opcode::RotateRight };
            constexpr std::array<std::uint64_t, 12> CountTable = { 0, 1, 7, 8, 15, 16, 31, 32, 33, 63, 64, 65 };
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const std::uint64_t value : ValueTable)
                {
                    for (const std::uint64_t count : CountTable)
                    {
                        failures += static_cast<std::uint32_t>(std::ranges::count(ShiftTable, false, [&](bil::Opcode code)
                        {
                            return formed(both, start, [&](bil::Builder& b)
                            {
                                keep(b, b.binary(code, b.constant(type, cut(value, type)), b.constant(type, cut(count, type))), type);
                            });
                        }));
                    }
                    for (const bil::Type from : BitTable)
                    {
                        if (bil::bitWidth(from) < bil::bitWidth(type))
                        {
                            failures += formed(both, start, [&](bil::Builder& b)
                            {
                                keep(b, b.convert(bil::Opcode::SignExtend, type, b.constant(from, cut(value, from))), type);
                            })
                                            ? 0
                                            : 1;
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);
            // A constant count widened to the shifted value's type, as the lifter has an
            // i386 shift's, is a constant count: the shift is formed, and so is the
            // widening.
            for (const std::uint64_t count : CountTable)
            {
                BJIT_CHECK(std::ranges::count(ShiftTable, false, [&](bil::Opcode code)
                {
                    return formed(both, start, [&](bil::Builder& b)
                    {
                        const bil::Value widened = b.convert(bil::Opcode::ZeroExtend, bil::Type::I64, b.constant(bil::Type::I32, count));
                        keep(b, b.binary(code, b.constant(bil::Type::I64, ValueTable[1]), widened), bil::Type::I64);
                    });
                }) == 0);
            }
            // A rotate by a count that is not a constant is its handler's still.
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            b.setState(lift::slots::EDX, b.binary(bil::Opcode::RotateLeft, b.getState(lift::slots::EAX), b.getState(lift::slots::ECX)));
            b.jump(0x12000);
            BJIT_CHECK(both.agree(block, start, amd64::forms(), AllFormed + 1));
        });

        const TestCase s_LaneFormsAgree("amd64's forms of an XMM register and of its f32 lanes leave what the interpreter leaves", []
        {
            BothWays both;
            ThreadContext start = startingState();
            for (std::size_t byte = 0; byte < 32; byte++)
            {
                start.XMM[byte / 16][byte % 16] = static_cast<std::uint8_t>(0x11 * byte + 7);
            }
            // Each lane of XMM0 as XMM1's lowest, the rest of XMM1 kept; XMM0 as XMM2.
            const auto blockOf = [](std::uint64_t lane)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value whole = b.getState(lift::slots::XMM);
                const bil::Value single = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, lane);
                b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), single }, 0));
                b.setState(lift::slots::XMM + 2, whole);
                b.jump(0x12000);
                return block;
            };
            std::uint32_t failures = 0;
            for (std::uint64_t lane = 0; lane < 4; lane++)
            {
                const bil::Block block = blockOf(lane);
                failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
            }
            BJIT_CHECK(failures == 0);
            // A lane that is not the lowest is brought there; the lowest is the register.
            const Host& host = amd64::host(false);
            const auto textOf = [&](const bil::Block& block) -> std::string
            {
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms());
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0);
                return covered ? print(covered->Code, host) : std::string();
            };
            const std::string third = textOf(blockOf(2));
            BJIT_CHECK(third.find("  pshufd.128 ") != std::string::npos && third.find(", 0x2\n") != std::string::npos && third.find("  movss.128 ") != std::string::npos);
            BJIT_CHECK(textOf(blockOf(0)).find("pshufd") == std::string::npos);
        });

        // XMM0's two lowest lanes as the f32s left and right.
        void setSingles(ThreadContext& context, float left, float right)
        {
            std::memcpy(&context.XMM[0][0], &left, sizeof(left));
            std::memcpy(&context.XMM[0][4], &right, sizeof(right));
        }

        const TestCase s_SingleFormsAgree("amd64's forms of f32 arithmetic leave what the interpreter leaves, in every rounding the guest's MXCSR asks for", []
        {
            BothWays both;
            ThreadContext start = startingState();
            const float denormal = std::numeric_limits<float>::denorm_min() * 3;
            const std::array<float, 12> valueTable = { 0.0f, -0.0f, 1.0f, 1.5f, 3.0f, -2.0f, 16777217.0f, denormal, std::numeric_limits<float>::max(), std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::signaling_NaN() };
            // To nearest, down, up and toward zero; then with results that underflow
            // flushed to zero, and with denormal operands read as zero.
            constexpr std::array<std::uint32_t, 6> ControlTable = { 0x1F80, 0x3F80, 0x5F80, 0x7F80, 0x9F80, 0x1FC0 };
            constexpr std::array<bil::Opcode, 4> BinaryTable = { bil::Opcode::FAdd, bil::Opcode::FSub, bil::Opcode::FMul, bil::Opcode::FDiv };
            // XMM1's lowest lane becomes what the operation makes of XMM0's two lowest.
            const auto blockOf = [](bil::Opcode code)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value whole = b.getState(lift::slots::XMM);
                const bil::Value left = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, 0);
                const bil::Value right = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, 1);
                const bil::Value control = b.getState(lift::slots::MXCSR);
                const bil::Value made = code == bil::Opcode::FSqrt ? b.emit(code, bil::Type::F32, { left, control }) : b.emit(code, bil::Type::F32, { left, right, control });
                b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), made }, 0));
                b.jump(0x12000);
                return block;
            };
            std::uint32_t failures = 0;
            for (const std::uint32_t control : ControlTable)
            {
                start.MXCSR = control;
                for (const float left : valueTable)
                {
                    setSingles(start, left, left);
                    const bil::Block root = blockOf(bil::Opcode::FSqrt);
                    failures += bil::verify(root) && both.agree(root, start, amd64::forms(), AllFormed) ? 0 : 1;
                    for (const float right : valueTable)
                    {
                        setSingles(start, left, right);
                        for (const bil::Opcode code : BinaryTable)
                        {
                            const bil::Block block = blockOf(code);
                            failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);

            // Around a handler's call, which runs with the host's own MXCSR, the guest's
            // is back before the next instruction that rounds by it: a third, toward
            // zero, before the call and after.
            start.MXCSR = 0x7F80;
            setSingles(start, 1.0f, 3.0f);
            bil::Block around{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(around);
            b.setSource(0x11000);
            const bil::Value whole = b.getState(lift::slots::XMM);
            const bil::Value one = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, 0);
            const bil::Value three = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, 1);
            const bil::Value control = b.getState(lift::slots::MXCSR);
            const bil::Value third = b.emit(bil::Opcode::FDiv, bil::Type::F32, { one, three, control });
            const bil::Value least = b.emit(bil::Opcode::FRem, bil::Type::F32, { third, three });
            const bil::Value again = b.emit(bil::Opcode::FDiv, bil::Type::F32, { least, three, control });
            b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), again }, 0));
            b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 2), third }, 0));
            b.jump(0x12000);
            BJIT_CHECK(bil::verify(around) && both.agree(around, start, amd64::forms(), AllFormed + 1));

            // An environment that is not the guest's MXCSR as it is there is the
            // handler's: a constant, and the register's value from before a write of it.
            bil::Block other{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder o(other);
            o.setSource(0x11000);
            const bil::Value held = o.getState(lift::slots::XMM);
            const bil::Value single = o.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { held }, 0);
            const bil::Value divisor = o.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { held }, 1);
            const bil::Value before = o.getState(lift::slots::MXCSR);
            o.setState(lift::slots::MXCSR, o.constant(bil::Type::I32, 0x1F80));
            const bil::Value stale = o.emit(bil::Opcode::FDiv, bil::Type::F32, { single, divisor, before });
            const bil::Value fixed = o.emit(bil::Opcode::FDiv, bil::Type::F32, { stale, divisor, o.constant(bil::Type::I32, 0x5F80) });
            o.setState(lift::slots::XMM + 1, o.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { o.getState(lift::slots::XMM + 1), fixed }, 0));
            o.jump(0x12000);
            BJIT_CHECK(bil::verify(other) && both.agree(other, start, amd64::forms(), AllFormed + 2));
        });

        // An f80 in the context's x87 register number, as FXSAVE has one.
        void setFloat(ThreadContext& context, std::size_t number, std::uint64_t significand, std::uint16_t top)
        {
            std::memcpy(context.FPR[number], &significand, sizeof(significand));
            std::memcpy(context.FPR[number] + sizeof(significand), &top, sizeof(top));
        }

        const TestCase s_FloatFormsAgree("amd64's forms of f80 arithmetic leave what the interpreter leaves, in every precision and rounding the guest's control word asks for", []
        {
            BothWays both;
            ThreadContext start = startingState();
            struct Float
            {
                std::uint64_t Significand;
                std::uint16_t Top;
            };
            // Zeros, one, values whose sums and quotients round, the ends of the range, a
            // denormal, the infinities and NaNs, quiet and signaling.
            constexpr std::array<Float, 14> FloatTable = { {
                { 0, 0 },
                { 0, 0x8000 },
                { 0x8000000000000000, 0x3FFF },
                { 0xC000000000000000, 0x4000 },
                { 0xAAAAAAAAAAAAAAAB, 0x3FFD },
                { 0x8000000000000001, 0xBFFF },
                { 0xFFFFFFFFFFFFFFFF, 0x403E },
                { 0x8000000000000000, 0x0001 },
                { 0xFFFFFFFFFFFFFFFF, 0x7FFE },
                { 0x0000000000000001, 0x0000 },
                { 0x8000000000000000, 0x7FFF },
                { 0x8000000000000000, 0xFFFF },
                { 0xC000000000001234, 0x7FFF },
                { 0xA000000000005678, 0xFFFF },
            } };
            // Each precision, 24 bits, 53 and 64, in each rounding: to nearest, down, up
            // and toward zero.
            constexpr std::array<std::uint16_t, 3> PrecisionTable = { 0x007F, 0x027F, 0x037F };
            constexpr std::array<std::uint16_t, 4> RoundingTable = { 0x0000, 0x0400, 0x0800, 0x0C00 };
            constexpr std::array<bil::Opcode, 4> BinaryTable = { bil::Opcode::FAdd, bil::Opcode::FSub, bil::Opcode::FMul, bil::Opcode::FDiv };
            // The x87 registers are an array's, read and written at the context's offsets
            // of constant indexes.
            constexpr std::uint32_t Accesses = AllFormed;
            // Register 2 becomes what the operation makes of registers 0 and 1.
            const auto blockOf = [](bil::Opcode code)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value left = b.getStateAt(lift::slots::FPR, b.constant(bil::Type::I32, 0));
                const bil::Value right = b.getStateAt(lift::slots::FPR, b.constant(bil::Type::I32, 1));
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value made = code == bil::Opcode::FSqrt ? b.emit(code, bil::Type::F80, { left, control }) : b.emit(code, bil::Type::F80, { left, right, control });
                b.setStateAt(lift::slots::FPR, b.constant(bil::Type::I32, 2), made);
                b.jump(0x12000);
                return block;
            };
            std::uint32_t failures = 0;
            for (const std::uint16_t precision : PrecisionTable)
            {
                for (const std::uint16_t rounding : RoundingTable)
                {
                    start.FPUControl = precision | rounding;
                    for (const Float& left : FloatTable)
                    {
                        setFloat(start, 0, left.Significand, left.Top);
                        const bil::Block root = blockOf(bil::Opcode::FSqrt);
                        failures += bil::verify(root) && both.agree(root, start, amd64::forms(), Accesses) ? 0 : 1;
                        for (const Float& right : FloatTable)
                        {
                            setFloat(start, 1, right.Significand, right.Top);
                            for (const bil::Opcode code : BinaryTable)
                            {
                                const bil::Block block = blockOf(code);
                                failures += bil::verify(block) && both.agree(block, start, amd64::forms(), Accesses) ? 0 : 1;
                            }
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);

            // An environment that is not the guest's control word as it is there is the
            // handler's: the word's value from before a write of it.
            start.FPUControl = 0x0C7F;
            setFloat(start, 0, 0x8000000000000000, 0x3FFF);
            setFloat(start, 1, 0xC000000000000000, 0x4000);
            bil::Block other{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder o(other);
            o.setSource(0x11000);
            const bil::Value one = o.getStateAt(lift::slots::FPR, o.constant(bil::Type::I32, 0));
            const bil::Value three = o.getStateAt(lift::slots::FPR, o.constant(bil::Type::I32, 1));
            const bil::Value before = o.getState(lift::slots::FPUControl);
            o.setState(lift::slots::FPUControl, o.constant(bil::Type::I16, 0x037F));
            const bil::Value stale = o.emit(bil::Opcode::FDiv, bil::Type::F80, { one, three, before });
            const bil::Value fresh = o.emit(bil::Opcode::FDiv, bil::Type::F80, { stale, three, o.getState(lift::slots::FPUControl) });
            o.setStateAt(lift::slots::FPR, o.constant(bil::Type::I32, 2), fresh);
            o.jump(0x12000);
            BJIT_CHECK(bil::verify(other) && both.agree(other, start, amd64::forms(), Accesses + 1));
        });

        const TestCase s_FloatConversionFormsAgree("amd64's forms of an f80's sign, rounding, integers and comparisons, and of the x87 registers at a computed index, leave what the interpreter leaves", []
        {
            BothWays both;
            ThreadContext start = startingState();
            struct Float
            {
                std::uint64_t Significand;
                std::uint16_t Top;
            };
            // Zeros, halves that round each way, the ends of an i32's range and an
            // i64's and values past them, a denormal, the infinities and NaNs.
            constexpr std::array<Float, 18> FloatTable = { {
                { 0, 0 },
                { 0, 0x8000 },
                { 0x8000000000000000, 0x3FFF },
                { 0xC000000000000000, 0x3FFF },
                { 0xA000000000000000, 0x4000 },
                { 0xA000000000000000, 0xC000 },
                { 0xFFFFFFFF00000000, 0x401D },
                { 0x8000000000000000, 0x401E },
                { 0x8000000000000000, 0xC01E },
                { 0x8000000080000000, 0xC01E },
                { 0xFFFFFFFFFFFFFFFF, 0x403D },
                { 0x8000000000000000, 0x403E },
                { 0x8000000000000000, 0xC03E },
                { 0x0000000000000001, 0x0000 },
                { 0x8000000000000000, 0x7FFF },
                { 0x8000000000000000, 0xFFFF },
                { 0xC000000000001234, 0x7FFF },
                { 0xA000000000005678, 0xFFFF },
            } };
            constexpr std::array<std::uint16_t, 4> RoundingTable = { 0x037F, 0x077F, 0x0B7F, 0x0F7F };
            // Of registers 0 and 1: 2 to 4 become the first's negation, magnitude and
            // rounding; EDX and MM0 its truncations; four flags its comparisons with the
            // second; 5 to 7 the integers EAX, MM1 and ECX's low 16 bits hold; and the
            // register after the one EBX numbers what that one holds.
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            const auto at = [&](std::uint64_t number)
            {
                return b.constant(bil::Type::I32, number);
            };
            const bil::Value left = b.getStateAt(lift::slots::FPR, at(0));
            const bil::Value right = b.getStateAt(lift::slots::FPR, at(1));
            const bil::Value control = b.getState(lift::slots::FPUControl);
            const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { control }, 10, 2);
            b.setStateAt(lift::slots::FPR, at(2), b.emit(bil::Opcode::FNeg, bil::Type::F80, { left }));
            b.setStateAt(lift::slots::FPR, at(3), b.emit(bil::Opcode::FAbs, bil::Type::F80, { left }));
            b.setStateAt(lift::slots::FPR, at(4), b.emit(bil::Opcode::FRound, bil::Type::F80, { left, mode }));
            // The conversions as the lifter makes them, with no width of their own.
            b.setState(lift::slots::EDX, b.emit(bil::Opcode::FloatToInt, bil::Type::I32, { left }));
            b.setState(lift::slots::MM, b.emit(bil::Opcode::FloatToInt, bil::Type::I64, { left }));
            setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { left, right }));
            setFlag(b, bil::Flag::ZF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { left, right }));
            setFlag(b, bil::Flag::SF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { left, right }));
            setFlag(b, bil::Flag::OF, b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { left, right }));
            b.setStateAt(lift::slots::FPR, at(5), b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::EAX), mode }));
            b.setStateAt(lift::slots::FPR, at(6), b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::MM + 1), mode }));
            b.setStateAt(lift::slots::FPR, at(7), b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.convert(bil::Opcode::Truncate, bil::Type::I16, b.getState(lift::slots::ECX)), mode }));
            const bil::Value number = b.getState(lift::slots::EBX);
            b.setStateAt(lift::slots::FPR, b.emit(bil::Opcode::Add, bil::Type::I32, { number, at(1) }), b.getStateAt(lift::slots::FPR, number));
            b.jump(0x12000);
            BJIT_CHECK(bil::verify(block));
            std::uint32_t failures = 0;
            std::uint32_t run = 0;
            for (const std::uint16_t rounding : RoundingTable)
            {
                start.FPUControl = rounding;
                for (const Float& first : FloatTable)
                {
                    for (const Float& second : FloatTable)
                    {
                        setFloat(start, 0, first.Significand, first.Top);
                        setFloat(start, 1, second.Significand, second.Top);
                        // An index past the array's length too, and integers at the
                        // ends of each width.
                        start.GPR[lift::slots::EBX] = run * 3;
                        start.GPR[lift::slots::EAX] = static_cast<std::uint32_t>(ValueTable[run % ValueTable.size()]);
                        start.GPR[lift::slots::ECX] = static_cast<std::uint32_t>(ValueTable[(run / 3) % ValueTable.size()]);
                        start.MM[1] = ValueTable[(run / 7) % ValueTable.size()];
                        run++;
                        failures += both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                    }
                }
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_FloatWidthFormsAgree("amd64's forms of an f80 made an f32 and an f64 and of those made an f80, and of an f80 constant, leave what the interpreter leaves, in every rounding the guest's control word asks for", []
        {
            BothWays both;
            ThreadContext start = startingState();
            struct Float
            {
                std::uint64_t Significand;
                std::uint16_t Top;
            };
            // Zeros, one, a third, values halfway between two f32s and two f64s, ones past
            // each type's greatest and within and below its denormals, an f80 denormal,
            // the infinities and NaNs.
            constexpr std::array<Float, 17> FloatTable = { {
                { 0, 0 },
                { 0, 0x8000 },
                { 0x8000000000000000, 0x3FFF },
                { 0xAAAAAAAAAAAAAAAB, 0xBFFD },
                { 0x8000008000000000, 0x3FFF },
                { 0x8000000000000400, 0x3FFF },
                { 0xFFFFFFFFFFFFFFFF, 0x407E },
                { 0x8000000000000000, 0x7FFE },
                { 0xC000000000000000, 0x3F6A },
                { 0xC000000000000000, 0xBF69 },
                { 0xC000000000000001, 0x3BCD },
                { 0x8000000000000000, 0x3BCB },
                { 0x0000000000000001, 0x0000 },
                { 0x8000000000000000, 0x7FFF },
                { 0x8000000000000000, 0xFFFF },
                { 0xC000000000001234, 0x7FFF },
                { 0xA000000000005678, 0xFFFF },
            } };
            // An f32's bits and an f64's: zeros, one, the least denormal and the greatest
            // value, an infinity, a quiet NaN and a signaling one.
            constexpr std::array<std::uint32_t, 8> SingleTable = { 0x00000000, 0x80000000, 0x3F800000, 0x00000001, 0x7F7FFFFF, 0xFF800000, 0x7FC01234, 0xFFA05678 };
            constexpr std::array<std::uint64_t, 8> DoubleTable = { 0x0000000000000000, 0x8000000000000000, 0x3FF0000000000000, 0x0000000000000001, 0x7FEFFFFFFFFFFFFF, 0xFFF0000000000000, 0x7FF8000000001234, 0xFFF4000000005678 };
            // The roundings, and one with a precision of 24 bits, which narrowing does not
            // go by.
            constexpr std::array<std::uint16_t, 5> ControlTable = { 0x037F, 0x077F, 0x0B7F, 0x0F7F, 0x007F };
            // The two bitcasts, which no form takes.
            constexpr std::uint32_t Bitcasts = 2;
            // Of register 0: XMM1's low lane becomes it as an f32, and MM0 it as an f64.
            // Registers 2 and 3 become XMM0's low lane and MM1's f64.
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            const auto at = [&](std::uint64_t number)
            {
                return b.constant(bil::Type::I32, number);
            };
            const bil::Value value = b.getStateAt(lift::slots::FPR, at(0));
            const bil::Value control = b.getState(lift::slots::FPUControl);
            const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F32, { value, control });
            b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), single }, 0));
            b.setState(lift::slots::MM, b.convert(bil::Opcode::Bitcast, bil::Type::I64, b.emit(bil::Opcode::FConvert, bil::Type::F64, { value, control })));
            const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
            b.setStateAt(lift::slots::FPR, at(2), b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, control }));
            b.setStateAt(lift::slots::FPR, at(3), b.emit(bil::Opcode::FConvert, bil::Type::F80, { b.convert(bil::Opcode::Bitcast, bil::Type::F64, b.getState(lift::slots::MM + 1)), control }));
            // Registers 4 and 5 become constants bit for bit: pi, and a signaling NaN.
            b.setStateAt(lift::slots::FPR, at(4), b.constant80(0xC90FDAA22168C235, 0x4000));
            b.setStateAt(lift::slots::FPR, at(5), b.constant80(0xA000000000005678, 0xFFFF));
            b.jump(0x12000);
            BJIT_CHECK(bil::verify(block));
            std::uint32_t failures = 0;
            std::uint32_t run = 0;
            for (const std::uint16_t word : ControlTable)
            {
                start.FPUControl = word;
                for (const Float& from : FloatTable)
                {
                    setFloat(start, 0, from.Significand, from.Top);
                    std::memcpy(&start.XMM[0][0], &SingleTable[run % SingleTable.size()], sizeof(std::uint32_t));
                    start.MM[1] = DoubleTable[run % DoubleTable.size()];
                    run++;
                    failures += both.agree(block, start, amd64::forms(), Bitcasts) ? 0 : 1;
                }
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_PackedFormsAgree("amd64's forms of f32 lanes' arithmetic, lesser and greater, and a v128's bits leave what the interpreter leaves, in every rounding the guest's MXCSR asks for", []
        {
            BothWays both;
            ThreadContext start = startingState();
            const float denormal = std::numeric_limits<float>::denorm_min() * 3;
            const std::array<float, 12> valueTable = { 0.0f, -0.0f, 1.0f, 1.5f, 3.0f, -2.0f, 16777217.0f, denormal, std::numeric_limits<float>::max(), std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::signaling_NaN() };
            constexpr std::array<std::uint32_t, 6> ControlTable = { 0x1F80, 0x3F80, 0x5F80, 0x7F80, 0x9F80, 0x1FC0 };
            constexpr std::array<bil::Opcode, 5> RoundedTable = { bil::Opcode::VFAdd, bil::Opcode::VFSub, bil::Opcode::VFMul, bil::Opcode::VFDiv, bil::Opcode::VFSqrt };
            constexpr std::array<bil::Opcode, 9> PlainTable = { bil::Opcode::VMin, bil::Opcode::VMax, bil::Opcode::VAnd, bil::Opcode::VOr, bil::Opcode::VXor, bil::Opcode::VAndNot, bil::Opcode::VUnpackLow, bil::Opcode::VUnpackHigh, bil::Opcode::SignMask };
            constexpr std::array<std::uint64_t, 4> ShuffleTable = { 0x7610, 0x4523, 0x5500, 0x6731 };
            // XMM2 becomes what the operation makes of XMM0 and XMM1.
            const auto blockOf = [](bil::Opcode code, std::uint64_t immediate = 0)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value left = b.getState(lift::slots::XMM);
                const bil::Value right = b.getState(lift::slots::XMM + 1);
                bil::Value made;
                if (code == bil::Opcode::SignMask)
                {
                    b.setState(lift::slots::EAX, b.vector(code, bil::LaneFormat::F32x4, { right }));
                    b.jump(0x12000);
                    return block;
                }
                if (bil::info(code).Shape == bil::Shape::RoundedVectorBinary)
                {
                    made = b.emit(code, bil::Type::V128, { left, right, b.getState(lift::slots::MXCSR) });
                }
                else if (bil::info(code).Shape == bil::Shape::RoundedVectorUnary)
                {
                    made = b.emit(code, bil::Type::V128, { right, b.getState(lift::slots::MXCSR) });
                }
                else
                {
                    made = b.vector(code, bil::LaneFormat::F32x4, { left, right }, immediate);
                }
                b.setState(lift::slots::XMM + 2, made);
                b.jump(0x12000);
                return block;
            };
            // Every pair of the values meets in some lane.
            const auto setLanes = [&](std::size_t first, std::size_t shift)
            {
                for (std::size_t lane = 0; lane < 4; lane++)
                {
                    const float left = valueTable[(first + lane) % valueTable.size()];
                    const float right = valueTable[(first + lane + shift) % valueTable.size()];
                    std::memcpy(&start.XMM[0][lane * 4], &left, sizeof(left));
                    std::memcpy(&start.XMM[1][lane * 4], &right, sizeof(right));
                }
            };
            std::uint32_t failures = 0;
            for (std::size_t first = 0; first < valueTable.size(); first += 4)
            {
                for (std::size_t shift = 0; shift < valueTable.size(); shift++)
                {
                    setLanes(first, shift);
                    for (const std::uint32_t control : ControlTable)
                    {
                        start.MXCSR = control;
                        for (const bil::Opcode code : RoundedTable)
                        {
                            const bil::Block block = blockOf(code);
                            failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                        }
                    }
                    // The lesser and the greater read a denormal as zero under DAZ, which
                    // the interpreter does not.
                    start.MXCSR = 0x1F80;
                    for (const bil::Opcode code : PlainTable)
                    {
                        const bil::Block block = blockOf(code);
                        failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                    }
                    for (std::uint64_t predicate = 0; predicate < static_cast<std::uint64_t>(bil::FloatPredicate::Count); predicate++)
                    {
                        const bil::Block block = blockOf(bil::Opcode::VFCmp, predicate);
                        failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                    }
                    // Lanes as SHUFPS takes them, the low two of XMM0 and the high two of
                    // XMM1; and one it does not, which is the handler's.
                    for (const std::uint64_t order : ShuffleTable)
                    {
                        const bil::Block block = blockOf(bil::Opcode::VShuffle, order);
                        failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                    }
                    const bil::Block crossed = blockOf(bil::Opcode::VShuffle, 0x0147);
                    failures += bil::verify(crossed) && both.agree(crossed, start, amd64::forms(), AllFormed + 1) ? 0 : 1;
                }
            }
            BJIT_CHECK(failures == 0);
            const Host& host = amd64::host(false);
            const bil::Block product = blockOf(bil::Opcode::VFMul);
            const auto prepared = bil::Interpreter::prepare(product);
            BJIT_CHECK(prepared.has_value());
            if (prepared)
            {
                const auto covered = cover({ .Code = product, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms());
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0);
                BJIT_CHECK(covered && print(covered->Code, host).find("  mulps.128 ") != std::string::npos);
            }
        });

        const TestCase s_IntegerLaneFormsAgree("amd64's forms of a v128's integer lanes leave what the interpreter leaves, at the ends of each lane's range", []
        {
            BothWays both;
            ThreadContext start = startingState();
            struct Lanewise
            {
                bil::Opcode Code;
                bil::LaneFormat Lanes;
            };
            constexpr bil::LaneFormat Bytes = bil::LaneFormat::I8x16;
            constexpr bil::LaneFormat Words = bil::LaneFormat::I16x8;
            constexpr bil::LaneFormat Doublewords = bil::LaneFormat::I32x4;
            constexpr bil::LaneFormat Quadwords = bil::LaneFormat::I64x2;
            constexpr Lanewise OperationTable[] = {
                { bil::Opcode::VAdd, Bytes }, { bil::Opcode::VAdd, Words }, { bil::Opcode::VAdd, Doublewords }, { bil::Opcode::VAdd, Quadwords }, { bil::Opcode::VSub, Bytes }, { bil::Opcode::VSub, Words }, { bil::Opcode::VSub, Doublewords }, { bil::Opcode::VSub, Quadwords }, { bil::Opcode::VMul, Words }, { bil::Opcode::VMulHigh, Words }, { bil::Opcode::VMulHighUnsigned, Words }, { bil::Opcode::VMulAddPairs, Words }, { bil::Opcode::VAddSaturate, Bytes }, { bil::Opcode::VAddSaturate, Words }, { bil::Opcode::VAddSaturateUnsigned, Bytes }, { bil::Opcode::VAddSaturateUnsigned, Words }, { bil::Opcode::VSubSaturate, Bytes }, { bil::Opcode::VSubSaturate, Words }, { bil::Opcode::VSubSaturateUnsigned, Bytes }, { bil::Opcode::VSubSaturateUnsigned, Words }, { bil::Opcode::VAverageUnsigned, Bytes }, { bil::Opcode::VAverageUnsigned, Words }, { bil::Opcode::VSumAbsoluteDifferences, Bytes }, { bil::Opcode::VCmpEqual, Bytes }, { bil::Opcode::VCmpEqual, Words }, { bil::Opcode::VCmpEqual, Doublewords }, { bil::Opcode::VCmpGreater, Bytes }, { bil::Opcode::VCmpGreater, Words }, { bil::Opcode::VCmpGreater, Doublewords }, { bil::Opcode::VPackSigned, Words }, { bil::Opcode::VPackSigned, Doublewords }, { bil::Opcode::VPackUnsigned, Words }, { bil::Opcode::VUnpackLow, Bytes }, { bil::Opcode::VUnpackLow, Words }, { bil::Opcode::VUnpackLow, Doublewords }, { bil::Opcode::VUnpackLow, Quadwords }, { bil::Opcode::VUnpackHigh, Bytes }, { bil::Opcode::VUnpackHigh, Words }, { bil::Opcode::VUnpackHigh, Doublewords }, { bil::Opcode::VUnpackHigh, Quadwords }, { bil::Opcode::VMin, Words }, { bil::Opcode::VMax, Words }, { bil::Opcode::VMinUnsigned, Bytes }, { bil::Opcode::VMaxUnsigned, Bytes }
            };
            // XMM2 becomes what the operation makes of XMM0 and XMM1.
            const auto blockOf = [](const Lanewise& operation)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                b.setState(lift::slots::XMM + 2, b.vector(operation.Code, operation.Lanes, { b.getState(lift::slots::XMM), b.getState(lift::slots::XMM + 1) }));
                b.jump(0x12000);
                return block;
            };
            // Bytes at the ends of the signed and unsigned ranges and beside them, which
            // make words and wider lanes at theirs too, each against each as the shift
            // turns XMM1's; then bytes of a generator's.
            constexpr std::array<std::uint8_t, 16> EdgeTable = { 0x00, 0x01, 0x7F, 0x80, 0xFF, 0xFE, 0x81, 0x7E, 0xFF, 0xFF, 0x00, 0x80, 0xFF, 0x7F, 0x00, 0x00 };
            std::uint32_t failures = 0;
            const auto run = [&]
            {
                for (const Lanewise& operation : OperationTable)
                {
                    const bil::Block block = blockOf(operation);
                    failures += bil::verify(block) && both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                }
            };
            for (std::size_t shift = 0; shift < EdgeTable.size(); shift++)
            {
                for (std::size_t i = 0; i < EdgeTable.size(); i++)
                {
                    start.XMM[0][i] = EdgeTable[i];
                    start.XMM[1][i] = EdgeTable[(i + shift) % EdgeTable.size()];
                }
                run();
            }
            std::uint32_t seed = 0x2545F491;
            for (std::size_t round = 0; round < 16; round++)
            {
                for (std::size_t i = 0; i < 32; i++)
                {
                    seed = seed * 1664525 + 1013904223;
                    start.XMM[i / 16][i % 16] = static_cast<std::uint8_t>(seed >> 24);
                }
                run();
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_LaneShiftFormsAgree("amd64's forms of lanes' shifts, word shuffles and moves, and lanes' conversions leave what the interpreter leaves, counts past a lane's width too", []
        {
            BothWays both;
            ThreadContext start = startingState();
            std::uint32_t seed = 0x9E3779B9;
            for (std::size_t i = 0; i < 16; i++)
            {
                seed = seed * 1664525 + 1013904223;
                start.XMM[0][i] = static_cast<std::uint8_t>(seed >> 24);
            }
            // The highest lane negative, for the arithmetic shifts.
            start.XMM[0][15] = 0x80;
            const auto finished = [](const bil::Block& block, bil::Builder& b) -> const bil::Block&
            {
                b.jump(0x12000);
                return block;
            };
            std::uint32_t failures = 0;
            const auto check = [&](const bil::Block& block, std::uint32_t generic = AllFormed)
            {
                failures += bil::verify(block) && both.agree(block, start, amd64::forms(), generic) ? 0 : 1;
            };
            struct Lanewise
            {
                bil::Opcode Code;
                bil::LaneFormat Lanes;
            };
            constexpr Lanewise ShiftTable[] = {
                { bil::Opcode::VShiftLeft, bil::LaneFormat::I16x8 }, { bil::Opcode::VShiftLeft, bil::LaneFormat::I32x4 }, { bil::Opcode::VShiftLeft, bil::LaneFormat::I64x2 }, { bil::Opcode::VShiftRight, bil::LaneFormat::I16x8 }, { bil::Opcode::VShiftRight, bil::LaneFormat::I32x4 }, { bil::Opcode::VShiftRight, bil::LaneFormat::I64x2 }, { bil::Opcode::VShiftRightArithmetic, bil::LaneFormat::I16x8 }, { bil::Opcode::VShiftRightArithmetic, bil::LaneFormat::I32x4 }
            };
            // The count a constant, and ECX's, which is 5 times the constant here.
            constexpr std::array<std::uint64_t, 12> CountTable = { 0, 1, 7, 15, 16, 17, 31, 32, 33, 63, 64, 0x100000001 };
            for (const Lanewise& shift : ShiftTable)
            {
                for (const std::uint64_t count : CountTable)
                {
                    bil::Block constant{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                    bil::Builder c(constant);
                    c.setSource(0x11000);
                    c.setState(lift::slots::XMM + 2, c.vector(shift.Code, shift.Lanes, { c.getState(lift::slots::XMM), c.constant(bil::Type::I64, count) }));
                    check(finished(constant, c));

                    start.GPR[lift::slots::ECX] = static_cast<std::uint32_t>(count * 5);
                    bil::Block counted{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                    bil::Builder r(counted);
                    r.setSource(0x11000);
                    const bil::Value wide = r.emit(bil::Opcode::ZeroExtend, bil::Type::I64, { r.getState(lift::slots::ECX) });
                    r.setState(lift::slots::XMM + 2, r.vector(shift.Code, shift.Lanes, { r.getState(lift::slots::XMM), wide }));
                    check(finished(counted, r));
                }
            }
            BJIT_CHECK(failures == 0);
            // PSHUFW's shuffles, the high words kept; and one that moves them, the handler's.
            for (const std::uint64_t order : { std::uint64_t{ 0x76543210 }, std::uint64_t{ 0x76540123 }, std::uint64_t{ 0x76543300 }, std::uint64_t{ 0x76541302 } })
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value whole = b.getState(lift::slots::XMM);
                b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::VShuffle, bil::LaneFormat::I16x8, { whole, whole }, order));
                check(finished(block, b));
            }
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value whole = b.getState(lift::slots::XMM);
                b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::VShuffle, bil::LaneFormat::I16x8, { whole, whole }, 0x01234567));
                check(finished(block, b), AllFormed + 1);
            }
            BJIT_CHECK(failures == 0);
            // Each word out to EAX, and EDX's low word in.
            start.GPR[lift::slots::EDX] = 0xDEADBEEF;
            for (std::uint64_t lane = 0; lane < 8; lane++)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value whole = b.getState(lift::slots::XMM);
                const bil::Value word = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::I16x8, { whole }, lane);
                b.setState(lift::slots::EAX, b.emit(bil::Opcode::ZeroExtend, bil::Type::I32, { word }));
                const bil::Value low = b.emit(bil::Opcode::Truncate, bil::Type::I16, { b.getState(lift::slots::EDX) });
                b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::I16x8, { whole, low }, lane));
                check(finished(block, b));
            }
            BJIT_CHECK(failures == 0);
            // Doublewords to singles and back, in each rounding, and truncated: values
            // that round, that do not fit, and a NaN.
            const std::array<float, 4> singleTable = { 2.5f, -3.5f, 3e9f, std::numeric_limits<float>::quiet_NaN() };
            const std::array<std::int32_t, 4> integerTable = { 16777217, -16777219, 0x7FFFFFFF, -5 };
            std::memcpy(&start.XMM[0][0], singleTable.data(), 16);
            std::memcpy(&start.XMM[1][0], integerTable.data(), 16);
            for (const std::uint32_t control : { 0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u })
            {
                start.MXCSR = control;
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { b.getState(lift::slots::MXCSR) }, 13, 2);
                b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::VIntToFloat, bil::LaneFormat::I32x4, { b.getState(lift::slots::XMM + 1), mode }));
                b.setState(lift::slots::XMM + 3, b.vector(bil::Opcode::VFloatToInt, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM), mode }));
                b.setState(lift::slots::XMM + 4, b.vector(bil::Opcode::VFloatToInt, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM), b.constant(bil::Type::I32, 3) }));
                check(finished(block, b));
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_SingleComparisonFormsAgree("amd64's forms of f32 comparisons, lesser and greater, and conversions leave what the interpreter leaves, NaNs and values out of range too", []
        {
            BothWays both;
            ThreadContext start = startingState();
            const float denormal = std::numeric_limits<float>::denorm_min() * 3;
            const std::array<float, 14> valueTable = { 0.0f, -0.0f, 1.0f, 1.5f, -2.5f, 16777217.0f, denormal, 2147483648.0f, -2147483648.0f, 4294967296.0f, std::numeric_limits<float>::max(), -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::signaling_NaN() };
            constexpr std::array<bil::Opcode, 4> CompareTable = { bil::Opcode::FCmpEqual, bil::Opcode::FCmpLess, bil::Opcode::FCmpLessEqual, bil::Opcode::FCmpUnordered };
            constexpr std::array<bil::Opcode, 2> SelectTable = { bil::Opcode::FMin, bil::Opcode::FMax };
            const auto lanes = [](bil::Builder& b)
            {
                const bil::Value whole = b.getState(lift::slots::XMM);
                return std::pair(b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, 0), b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { whole }, 1));
            };
            std::uint32_t failures = 0;
            for (const float left : valueTable)
            {
                for (const float right : valueTable)
                {
                    setSingles(start, left, right);
                    for (const bil::Opcode code : CompareTable)
                    {
                        // As a value, and as the condition of a select, read from the
                        // flags.
                        failures += formed(both, start, [&](bil::Builder& b)
                        {
                            const auto [first, second] = lanes(b);
                            const bil::Value holds = b.emit(code, bil::Type::I1, { first, second });
                            keep(b, holds, bil::Type::I1);
                            b.setState(lift::slots::ECX, b.select(holds, b.constant(bil::Type::I32, 7), b.constant(bil::Type::I32, 9)));
                        })
                                        ? 0
                                        : 1;
                    }
                    for (const bil::Opcode code : SelectTable)
                    {
                        failures += formed(both, start, [&](bil::Builder& b)
                        {
                            const auto [first, second] = lanes(b);
                            const bil::Value chosen = b.emit(code, bil::Type::F32, { first, second });
                            b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), chosen }, 0));
                        })
                                        ? 0
                                        : 1;
                    }
                }
                // Truncated to an i32 and to an i64.
                setSingles(start, left, left);
                for (const bil::Type type : { bil::Type::I32, bil::Type::I64 })
                {
                    failures += formed(both, start, [&](bil::Builder& b)
                    {
                        keep(b, b.emit(bil::Opcode::FloatToInt, type, { lanes(b).first }, 0, bil::bitWidth(type)), type);
                    })
                                    ? 0
                                    : 1;
                }
            }
            BJIT_CHECK(failures == 0);

            // An integer as an f32, in each rounding: those that no f32 is, too.
            constexpr std::array<std::uint32_t, 4> ControlTable = { 0x1F80, 0x3F80, 0x5F80, 0x7F80 };
            for (const std::uint32_t control : ControlTable)
            {
                start.MXCSR = control;
                for (const std::uint64_t value : ValueTable)
                {
                    start.GPR[lift::slots::ECX] = static_cast<std::uint32_t>(value);
                    for (const bil::Type type : { bil::Type::I32, bil::Type::I64 })
                    {
                        failures += formed(both, start, [&](bil::Builder& b)
                        {
                            // The i64 is the i32 sign-extended and shifted up, past what an f32 holds.
                            const bil::Value held = b.getState(lift::slots::ECX);
                            const bil::Value integer = type == bil::Type::I32 ? held : b.binary(bil::Opcode::ShiftLeft, b.convert(bil::Opcode::SignExtend, type, held), b.constant(type, 7));
                            const bil::Value mode = b.extract(bil::Type::I32, b.getState(lift::slots::MXCSR), 13, 2);
                            const bil::Value made = b.emit(bil::Opcode::IntToFloat, bil::Type::F32, { integer, mode }, 0, bil::bitWidth(type));
                            b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), made }, 0));
                        })
                                        ? 0
                                        : 1;
                    }
                }
            }
            BJIT_CHECK(failures == 0);
        });

        // The value of type the guest's ECX is, cut or widened to it: no constant.
        bil::Value countIn(bil::Builder& b, bil::Type type)
        {
            const bil::Value held = b.getState(lift::slots::ECX);
            if (type == bil::Type::I32)
            {
                return held;
            }
            return b.convert(type == bil::Type::I64 ? bil::Opcode::ZeroExtend : bil::Opcode::Truncate, type, held);
        }

        const TestCase s_RegisterShiftFormsAgree("amd64's forms of a shift by a count in a register leave what the interpreter leaves, counts past the type's bits too", []
        {
            // The forms are of processors that shift by a register's count with the flags
            // left; on another, each shift is its handler's.
            const std::uint32_t generic = HostFeatures::detect().BMI2 ? AllFormed : AllFormed + 1;
            BothWays both;
            ThreadContext start = startingState();
            constexpr std::array<bil::Opcode, 3> ShiftTable = { bil::Opcode::ShiftLeft, bil::Opcode::ShiftRight, bil::Opcode::ShiftRightArithmetic };
            constexpr std::array<std::uint32_t, 14> CountTable = { 0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 0x80, 0xFFFFFFFF };
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const std::uint64_t value : ValueTable)
                {
                    for (const std::uint32_t count : CountTable)
                    {
                        start.GPR[lift::slots::ECX] = count;
                        for (const bil::Opcode code : ShiftTable)
                        {
                            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                            bil::Builder b(block);
                            b.setSource(0x11000);
                            keep(b, b.binary(code, b.constant(type, cut(value, type)), countIn(b, type)), type);
                            b.jump(0x12000);
                            failures += bil::verify(block) && both.agree(block, start, amd64::forms(), generic) ? 0 : 1;
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);

            if (generic != AllFormed)
            {
                return;
            }
            // An i32's is the one instruction; an i8's has its count cut to three bits,
            // and where its sign is kept, the value sign-extended before.
            const Host& host = amd64::host(false);
            const auto textOf = [&](bil::Opcode code, bil::Type type) -> std::string
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                keep(b, b.binary(code, countIn(b, type), countIn(b, type)), type);
                b.jump(0x12000);
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms());
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0);
                return covered ? print(covered->Code, host) : std::string();
            };
            const auto has = [](const std::string& text, std::string_view part)
            {
                return text.find(part) != std::string::npos;
            };
            const std::string whole = textOf(bil::Opcode::ShiftLeft, bil::Type::I32);
            BJIT_CHECK(has(whole, "  shlx.32 ") && !has(whole, "and.32") && !has(whole, "movzx"));
            const std::string narrow = textOf(bil::Opcode::ShiftRightArithmetic, bil::Type::I8);
            BJIT_CHECK(has(narrow, ", 0x7\n") && has(narrow, "  movsx.8 ") && has(narrow, "  sarx.32 ") && has(narrow, "  movzx.8 "));
            const std::string right = textOf(bil::Opcode::ShiftRight, bil::Type::I16);
            BJIT_CHECK(has(right, ", 0xf\n") && has(right, "  shrx.32 ") && !has(right, "movsx"));
        });

        const TestCase s_BitFieldFormsAgree("amd64's truncation, extract and insert forms leave what the interpreter leaves, of every field", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            constexpr std::array<unsigned, 9> OffsetTable = { 0, 1, 7, 8, 15, 16, 31, 32, 63 };
            constexpr std::array<unsigned, 9> BitCountTable = { 1, 7, 8, 9, 16, 31, 32, 33, 64 };
            constexpr std::array<std::uint64_t, 4> FieldValueTable = { 0, 0xFFFFFFFFFFFFFFFF, 0x123456789ABCDEF0, 0xA5A5A5A55A5A5A5A };
            // The narrowest type that holds a field.
            const auto holding = [](unsigned bits)
            {
                return *std::ranges::find_if(BitTable, [&](bil::Type type)
                {
                    return bil::bitWidth(type) >= bits;
                });
            };
            std::uint32_t failures = 0;
            std::uint32_t fields = 0;
            for (const bil::Type from : IntegerTable)
            {
                for (const bil::Type to : BitTable)
                {
                    if (bil::bitWidth(to) >= bil::bitWidth(from))
                    {
                        continue;
                    }
                    for (const std::uint64_t value : ValueTable)
                    {
                        failures += formed(both, start, [&](bil::Builder& b)
                        {
                            keep(b, b.convert(bil::Opcode::Truncate, to, b.constant(from, cut(value, from))), to);
                        })
                                        ? 0
                                        : 1;
                    }
                }
            }
            for (const bil::Type type : BitTable)
            {
                for (const unsigned offset : OffsetTable)
                {
                    for (const unsigned bits : BitCountTable)
                    {
                        if (offset + bits > bil::bitWidth(type))
                        {
                            continue;
                        }
                        fields++;
                        for (const std::uint64_t value : FieldValueTable)
                        {
                            // The field, as its narrowest type and as an i64.
                            for (const bil::Type to : { holding(bits), bil::Type::I64 })
                            {
                                failures += formed(both, start, [&](bil::Builder& b)
                                {
                                    keep(b, b.extract(to, b.constant(type, cut(value, type)), offset, bits), to);
                                })
                                                ? 0
                                                : 1;
                            }
                            if (type == bil::Type::I1)
                            {
                                continue;
                            }
                            // Into the value, from a part of each type that has the bits.
                            for (const bil::Type part : BitTable)
                            {
                                if (bil::bitWidth(part) < bits)
                                {
                                    continue;
                                }
                                for (const std::uint64_t inserted : FieldValueTable)
                                {
                                    failures += formed(both, start, [&](bil::Builder& b)
                                    {
                                        keep(b, b.insert(b.constant(type, cut(value, type)), b.constant(part, cut(inserted, part)), offset, bits), type);
                                    })
                                                    ? 0
                                                    : 1;
                                }
                            }
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);
            // Fields at both ends of each type, and across an i64's halves.
            BJIT_CHECK(fields > 60);
        });

        const TestCase s_BitStateFormsAgree("amd64's forms of guest state read and write i1 slots at their bits", []
        {
            BothWays both;
            constexpr std::array<std::uint32_t, 5> BitSlotTable = { lift::slots::DF, lift::slots::C0, lift::slots::C1, lift::slots::C2, lift::slots::C3 };
            // Bit 1 is always set; then the arithmetic flags, DF, and some of them.
            constexpr std::array<std::uint32_t, 4> FlagsTable = { 0x202, 0xAD7, 0x602, 0xA43 };
            constexpr std::array<std::uint16_t, 2> StatusTable = { 0, 0x4700 };
            std::uint32_t failures = 0;
            for (const std::uint32_t flags : FlagsTable)
            {
                for (const std::uint16_t status : StatusTable)
                {
                    ThreadContext start = startingState();
                    start.EFLAGS = flags;
                    start.FPUStatus = status;
                    // Each slot becomes the one after it, every other one complemented.
                    failures += formed(both, start, [&](bil::Builder& b)
                    {
                        std::array<bil::Value, BitSlotTable.size()> read{};
                        for (std::size_t i = 0; i < BitSlotTable.size(); i++)
                        {
                            read[i] = b.getState(BitSlotTable[i]);
                        }
                        for (std::size_t i = 0; i < BitSlotTable.size(); i++)
                        {
                            const bil::Value next = read[(i + 1) % BitSlotTable.size()];
                            b.setState(BitSlotTable[i], i % 2 == 0 ? next : b.unary(bil::Opcode::Not, next));
                        }
                    })
                                    ? 0
                                    : 1;
                }
            }
            BJIT_CHECK(failures == 0);
        });

        const TestCase s_StateFormsAgree("amd64's forms of guest state read and write slots of each integer type at their homes", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            // An i32's, an i64's, an i8's and an i16's: the narrow ones read zero-extended.
            const bil::Value eax = b.getState(lift::slots::EAX);
            const bil::Value mm = b.getState(lift::slots::MM + 1);
            const bil::Value tags = b.getState(lift::slots::FPUTags);
            const bil::Value control = b.getState(lift::slots::FPUControl);
            b.setState(lift::slots::EBX, b.binary(bil::Opcode::Add, eax, b.getState(lift::slots::ECX)));
            b.setState(lift::slots::MM + 3, b.binary(bil::Opcode::Sub, mm, b.getState(lift::slots::MM)));
            b.setState(lift::slots::FPUTags, b.unary(bil::Opcode::Not, tags));
            b.setState(lift::slots::ESI, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, b.unary(bil::Opcode::Neg, control)));
            b.setState(lift::slots::EDI, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, tags));
            // An i1's, and what the forms make of i1s.
            const bil::Value carry = flagOf(b, bil::Flag::CF);
            const bil::Value one = b.constant(bil::Type::I1, 1);
            setFlag(b, bil::Flag::ZF, b.unary(bil::Opcode::Not, carry));
            setFlag(b, bil::Flag::SF, b.binary(bil::Opcode::Xor, carry, one));
            setFlag(b, bil::Flag::OF, b.binary(bil::Opcode::And, b.binary(bil::Opcode::Or, carry, one), one));
            b.jump(0x12000);
            BJIT_CHECK(both.agree(block, start, amd64::forms(), AllFormed));
            ThreadContext carrying = start;
            carrying.EFLAGS |= 1;
            BJIT_CHECK(both.agree(block, carrying, amd64::forms(), AllFormed));
            // The same block by the generic form alone is what both stand on.
            BJIT_CHECK(both.agree(block, start, FormTable{}, static_cast<std::uint32_t>(block.Operations.size())));
        });

        // How many of the block's instructions of the host's code write the context's byte
        // at offset.
        std::size_t writesOf(const Block& block, std::uint16_t code, std::uint32_t offset)
        {
            return static_cast<std::size_t>(std::ranges::count_if(block.Instructions, [&](const Instruction& instruction)
            {
                return instruction.Kind == InstructionKind::Host && instruction.Code == code && instruction.Operands[0].Kind == OperandKind::Memory && instruction.Operands[0].Memory.Displacement == static_cast<std::int32_t>(offset);
            }));
        }

        const TestCase s_DefersBits("Cover writes the bits of one byte of the context at once where nothing between may see them, and before what reads the byte", []
        {
            const Host& host = amd64::host(false);
            const Boundary edge = boundary(host, true, true);
            constexpr std::uint16_t And = amd64::codeOf(amd64::Code::And);
            constexpr std::uint16_t Or = amd64::codeOf(amd64::Code::Or);
            // The byte of the x87 status word that C0, C1, C2 and C3 are bits of.
            constexpr std::uint32_t Conditions = offsetof(ThreadContext, FPUStatus) + 1;
            const auto covering = [&](const std::function<void(bil::Builder&)>& build, bool deferred) -> std::optional<Block>
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                build(b);
                b.jump(0x12000);
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return std::nullopt;
                }
                auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, edge, amd64::forms(), true, deferred);
                BJIT_CHECK(covered && verify(covered->Code, host));
                return covered ? std::optional(std::move(covered->Code)) : std::nullopt;
            };
            // C0, C1 and C2, all of one byte: one and and one or on it, and three of each
            // written bit by bit.
            const auto three = [](bil::Builder& b)
            {
                const bil::Value bit = b.constant(bil::Type::I1, 1);
                b.setState(lift::slots::C0, bit);
                b.setState(lift::slots::C1, bit);
                b.setState(lift::slots::C2, bit);
            };
            const auto together = covering(three, true);
            const auto apart = covering(three, false);
            BJIT_CHECK(together && writesOf(*together, And, Conditions) == 1 && writesOf(*together, Or, Conditions) == 1);
            BJIT_CHECK(apart && writesOf(*apart, And, Conditions) == 3 && writesOf(*apart, Or, Conditions) == 3);
            // A read of the byte between two of them has the first written before it,
            // and a bit written twice with nothing between is written once.
            const auto read = covering([](bil::Builder& b)
            {
                const bil::Value bit = b.constant(bil::Type::I1, 1);
                b.setState(lift::slots::C0, bit);
                b.setState(lift::slots::C0, b.constant(bil::Type::I1, 0));
                b.setState(lift::slots::C1, b.getState(lift::slots::C2));
            }, true);
            BJIT_CHECK(read && writesOf(*read, And, Conditions) == 2 && writesOf(*read, Or, Conditions) == 2);
        });

        const TestCase s_StoresAddresses("A lazy boundary stores an instruction's address only where a handler, a hook or a watch may read it", []
        {
            const Host& host = amd64::host(false);
            const Sample sample;
            const auto stored = [](const Block& block)
            {
                return std::ranges::count(block.Markers, true, &Marker::Stored);
            };
            // By forms nothing reads it: an access that faults has its address from the
            // fault's site, and an exit stores where it goes. By handlers, each may.
            const auto formed = cover(sample.source(), sample.Markers, boundary(host, true, true), amd64::forms());
            const auto generic = cover(sample.source(), sample.Markers, boundary(host, true, true), {});
            const auto plain = cover(sample.source(), sample.Markers, boundary(host, true, false), amd64::forms());
            BJIT_CHECK(formed && generic && plain);
            if (formed && generic && plain)
            {
                const auto seen = std::ranges::count_if(sample.Markers, [](const Marker& marker)
                {
                    return marker.Hooked || marker.Watched;
                });
                BJIT_CHECK(!formed->Code.Markers.empty() && stored(plain->Code) == static_cast<std::ptrdiff_t>(plain->Code.Markers.size()));
                BJIT_CHECK(formed->GenericForms != 0 || stored(formed->Code) == seen);
                BJIT_CHECK(stored(generic->Code) >= seen && stored(generic->Code) >= 1);
            }
        });

        // eax = [esi], then a jump.
        bil::Block loadingBlock()
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            b.setState(lift::slots::EAX, b.load(bil::Type::I32, b.getState(lift::slots::ESI), bil::Ordering::Shared));
            b.jump(0x12000);
            return block;
        }

        // How many of the block's copies store a general register to memory, and load one.
        std::pair<std::size_t, std::size_t> generalCopies(const Block& block)
        {
            std::size_t stores = 0;
            std::size_t loads = 0;
            for (const Instruction& instruction : block.Instructions)
            {
                stores += isStore(instruction) && instruction.Operands[1].Host.Class == RegisterClass::General ? 1 : 0;
                loads += isLoad(instruction) && instruction.Operands[0].Host.Class == RegisterClass::General ? 1 : 0;
            }
            return { stores, loads };
        }

        const TestCase s_KeepsHomes("A resident boundary keeps the general registers in their homes within a block: their slots' forms copy the registers, and a call and the landing have them in the context", []
        {
            const Host& host = amd64::host(false);
            const Boundary edge = boundary(host, true);
            const std::size_t general = static_cast<std::size_t>(std::ranges::count(host.Homes, RegisterClass::General, [](const Home& home)
            {
                return home.Register.Class;
            }));
            BJIT_CHECK(general == 8);
            constexpr HostRegister First{ RegisterClass::General, 0 };
            BJIT_CHECK(residentOf(host, edge.Within, offsetof(ThreadContext, GPR), 4) == First);
            BJIT_CHECK(!residentOf(host, boundary(host).Within, offsetof(ThreadContext, GPR), 4));
            BJIT_CHECK(!residentOf(host, edge.Within, offsetof(ThreadContext, GPR), 2));
            BJIT_CHECK(!residentOf(host, edge.Within, offsetof(ThreadContext, EFLAGS), 8));
            // By forms, the registers are never in the context: the block is entered and
            // left by a linked jump with them in their homes.
            const Sample sample;
            const auto covered = cover(sample.source(), {}, edge, amd64::forms());
            BJIT_CHECK(covered && verify(covered->Code, host));
            if (covered)
            {
                const std::string text = print(covered->Code, host);
                BJIT_CHECK(text.find("  copy v1, rax\n") != std::string::npos && text.find("  copy rax, v3\n") != std::string::npos);
                BJIT_CHECK(generalCopies(covered->Code) == std::pair(std::size_t{ 0 }, std::size_t{ 0 }));
            }
            // A handler that touches guest state or ends the block finds them in the
            // context, and leaves them there: the getstate's, the setstate's and the
            // jump's have all of them stored before the call, and loaded after it where
            // the block goes on. The constant's and the add's only compute: around those,
            // only the registers a call may change are. Only the jump's may end the
            // block, so only its call has an exit after it.
            const std::size_t changed = static_cast<std::size_t>(std::ranges::count_if(host.Homes, [&](const Home& home)
            {
                return home.Register.Class == RegisterClass::General && host.Clobbered(home.Register);
            }));
            BJIT_CHECK(changed > 0 && changed < general);
            const auto generic = cover(sample.source(), {}, edge, {});
            BJIT_CHECK(generic && verify(generic->Code, host) && generic->GenericForms == 5);
            if (generic)
            {
                BJIT_CHECK(generalCopies(generic->Code) == std::pair(3 * general + 2 * changed, 2 * general + 2 * changed));
                BJIT_CHECK(countOf(generic->Code, InstructionKind::Call) == 5 && countOf(generic->Code, InstructionKind::Exit) == 1);
            }
            // A fault leaves by the landing, which stores them: the thread stops with
            // its state in the context.
            const bil::Block block = loadingBlock();
            const auto prepared = bil::Interpreter::prepare(block);
            BJIT_CHECK(bil::verify(block) && prepared);
            if (!prepared)
            {
                return;
            }
            const auto loading = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, edge, amd64::forms());
            BJIT_CHECK(loading && verify(loading->Code, host));
            if (loading)
            {
                const std::string text = print(loading->Code, host);
                // The load's landing stores the status flags the block is entered with.
                BJIT_CHECK(text.find("  copy v1, rsi\n  mov.32 v2, guest[v1]:4 faults L0\n  copy rax, v2\n") != std::string::npos && text.find(leaving(0) + "  exit linked 0x00012000\n") != std::string::npos);
                BJIT_CHECK(text.find("L0:\n" + statusStored(3, 0)) != std::string::npos);
                BJIT_CHECK(generalCopies(loading->Code) == std::pair(general, std::size_t{ 0 }));
                // The XMM registers after them, which stay in their homes too, and XMM8,
                // ST(0)'s home.
                BJIT_CHECK(text.find(std::format("  copy [r15+0x1c]:4, rdi\n  copy [r15+{:#x}]:16, xmm0\n", offsetof(ThreadContext, XMM))) != std::string::npos && text.ends_with(std::format("  copy [r15+{:#x}]:16, xmm7\n  copy [r15+{:#x}]:8, xmm8\n  exit stopped\n", offsetof(ThreadContext, XMM) + 7 * 16, offsetof(ThreadContext, ST0))));
            }
        });

        const TestCase s_BringsLazily("A lazy boundary brings a part of guest state between its home and the context only where something needs it there", []
        {
            const Host& host = amd64::host(false);
            const Boundary edge = boundary(host, true, true);
            // The copies between a home and the context: stores and loads.
            const auto copies = [](const Block& block) -> std::pair<std::size_t, std::size_t>
            {
                return { static_cast<std::size_t>(std::ranges::count_if(block.Instructions, isStore)), static_cast<std::size_t>(std::ranges::count_if(block.Instructions, isLoad)) };
            };
            // By forms, nothing: the registers stay where they are, and the status flags in
            // the host's flags, as the block is entered with them.
            const Sample sample;
            const auto covered = cover(sample.source(), {}, edge, amd64::forms());
            BJIT_CHECK(covered && verify(covered->Code, host));
            if (covered)
            {
                const std::string text = print(covered->Code, host);
                BJIT_CHECK(copies(covered->Code) == std::pair(std::size_t{ 0 }, std::size_t{ 0 }));
                BJIT_CHECK(!text.contains(" rflags") && text.ends_with(leaving(0) + "  exit linked 0x00012000\n"));
            }
            // By handlers: the first that touches guest state finds all of it in the
            // context, stored once, and nothing is loaded again, as the block leaves as
            // its last handler recorded. A handler that computes integers alone has no
            // need of the host's control values: FloatControl loads them for the three
            // that touch guest state, and for the exit.
            const auto generic = cover(sample.source(), {}, edge, {});
            BJIT_CHECK(generic && verify(generic->Code, host) && generic->GenericForms == 5);
            if (generic)
            {
                Block code = generic->Code;
                BJIT_CHECK(copies(code) == std::pair(carriedHomes(host), std::size_t{ 0 }));
                BJIT_CHECK(std::ranges::count(code.Calls, true, &GenericCall::HostControls) == 3);
                const std::size_t before = code.Instructions.size();
                writeControls(code, host);
                BJIT_CHECK(verify(code, host) && code.Instructions.size() == before + 2 * 4);
                // By what the registers are known to hold, once: nothing between the
                // first of them and the exit writes either.
                Block once = generic->Code;
                writeControls(once, host, true);
                BJIT_CHECK(verify(once, host) && once.Instructions.size() == before + 2);
            }
            // An access that may fault goes on at a landing that stores what is not in
            // the context where the access is: here every part, and nothing is loaded.
            const bil::Block block = loadingBlock();
            const auto prepared = bil::Interpreter::prepare(block);
            BJIT_CHECK(bil::verify(block) && prepared);
            if (!prepared)
            {
                return;
            }
            const auto loading = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, edge, amd64::forms());
            BJIT_CHECK(loading && verify(loading->Code, host));
            if (loading)
            {
                BJIT_CHECK(copies(loading->Code) == std::pair(carriedHomes(host), std::size_t{ 0 }));
                BJIT_CHECK(print(loading->Code, host).ends_with(std::format("  copy [r15+{:#x}]:4, mxcsr\n  copy [r15+{:#x}]:8, xmm8\n  exit stopped\n", offsetof(ThreadContext, MXCSR), offsetof(ThreadContext, ST0))));
            }
        });

        const TestCase s_CarriesStack("The x87 stack is in the host's at a block's edges where the stubs carry it: passed through a block that leaves it alone, and stored within one that touches it", []
        {
            const Host& host = amd64::host(false);
            const auto part = static_cast<std::size_t>(std::ranges::find_if_not(host.Homes, isCarried) - host.Homes.begin());
            BJIT_CHECK(part < host.Homes.size());
            if (part >= host.Homes.size())
            {
                return;
            }
            const Boundary context = boundary(host, true, true);
            BJIT_CHECK(context.Entry[part] == Location::Slot && context.Seen[part] == Location::Slot && context.Linked[part] == Location::Slot && context.Within[part] == Location::Slot && !context.Moved[part]);
            const Boundary passed = boundary(host, true, true, StackResidence::Passed);
            BJIT_CHECK(passed.Entry[part] == Location::Home && passed.Seen[part] == Location::Home && passed.Linked[part] == Location::Home && passed.Within[part] == Location::Home && passed.Dispatched[part] == Location::Slot && passed.Moved[part]);
            const Boundary stored = boundary(host, true, true, StackResidence::Stored);
            BJIT_CHECK(stored.Entry[part] == Location::Home && stored.Linked[part] == Location::Home && stored.Within[part] == Location::Slot && stored.Moved[part]);

            // A block of integers leaves the stack where it is: nothing copies it.
            const Sample sample;
            BJIT_CHECK(!touchesStack(sample.Code, host));
            const auto through = cover(sample.source(), {}, passed, amd64::forms());
            BJIT_CHECK(through && verify(through->Code, host));
            if (through)
            {
                BJIT_CHECK(std::ranges::none_of(through->Code.Instructions, movesStack));
            }
            // By handlers, which leave the x87 alone, it stays where it is too: those that
            // touch guest state but not the stack's slots find it in the host's.
            const auto handled = cover(sample.source(), {}, passed, {});
            BJIT_CHECK(handled && verify(handled->Code, host));
            if (handled)
            {
                BJIT_CHECK(std::ranges::none_of(handled->Code.Instructions, movesStack));
            }

            // One that writes the stack's top touches it: stored before anything else of
            // the block's but the status flags it is entered with, lazy as the boundary is,
            // and loaded once, for the linked exit.
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            b.setState(lift::slots::FPUTop, b.constant(bil::Type::I32, 3));
            b.jump(0x12000);
            const auto prepared = bil::Interpreter::prepare(block);
            BJIT_CHECK(bil::verify(block) && prepared && touchesStack(block, host));
            if (!prepared)
            {
                return;
            }
            const auto touching = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, stored, amd64::forms());
            BJIT_CHECK(touching && verify(touching->Code, host));
            if (touching)
            {
                const std::vector<Instruction>& instructions = touching->Code.Instructions;
                BJIT_CHECK(std::ranges::count_if(instructions, movesStack) == 2);
                BJIT_CHECK(instructions.size() > 1 && instructions.front().Code == host.EnterFlags && movesStack(instructions[1]) && isStore(instructions[1]));
                const auto last = std::ranges::find_if(instructions.rbegin(), instructions.rend(), movesStack);
                BJIT_CHECK(last != instructions.rend() && isLoad(*last));
                BJIT_CHECK(print(touching->Code, host).contains("  copy x87, [r15"));
            }
        });

        const TestCase s_ComputesInPlace("A block whose operations of the x87 stack each have an instruction of the host's in place computes on the guest's stack in the host's, and any other stores it", []
        {
            const Host& host = amd64::host(false);
            BothWays both;
            ThreadContext start = startingState();
            // The four entries from the top hold a value, in registers 5, 6, 7 and 0: a
            // block may push four more.
            start.FPUTop = 5;
            start.FPUTags = 0xE1;
            for (std::size_t number = 0; number < 8; number++)
            {
                setFloat(start, number, 0x8000000000000000 | (std::uint64_t{ number + 1 } << 8), static_cast<std::uint16_t>(0x3FFF + number));
            }
            constexpr std::uint32_t Stack = lift::slots::FPR;
            using Build = void (*)(bil::Builder&);
            struct Case
            {
                Build Make;
                bool Resident;
                // How many instructions of the guest's entries the block is, resident.
                std::size_t Entries;
                // Whether its instructions are the vendor's in their last bits, which the
                // interpreter's are not: resident only with Transcendentals.
                bool Vendor = false;
            };
            constexpr std::array<Case, 59> CaseTable = { {
                // fcomip st0, st1 as the lifter makes it: EFLAGS of the two, then a pop.
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 1);
                const bil::Value unordered = b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { top, below });
                setFlag(b, bil::Flag::CF, b.binary(bil::Opcode::Or, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { top, below }), unordered));
                setFlag(b, bil::Flag::ZF, b.binary(bil::Opcode::Or, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { top, below }), unordered));
                setFlag(b, bil::Flag::PF, unordered);
                b.popState(Stack, 1);
            },
                  true, 4 },
                // An entry against the top, each way, and of one with itself.
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value third = b.getStateFromTop(Stack, 2);
                setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { third, top }));
                setFlag(b, bil::Flag::ZF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { third, top }));
                setFlag(b, bil::Flag::SF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { top, third }));
                setFlag(b, bil::Flag::OF, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { top, top }));
                setFlag(b, bil::Flag::PF, b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { third, top }));
            },
                  true, 5 },
                // A NaN pushed and compared with the top below it, every way.
                { [](bil::Builder& b)
            {
                b.pushState(Stack, b.constant80(0xC000000000000000, 0x7FFF));
                const bil::Value nan = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 1);
                setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { nan, below }));
                setFlag(b, bil::Flag::ZF, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { below, nan }));
                setFlag(b, bil::Flag::SF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { below, nan }));
                setFlag(b, bil::Flag::OF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { nan, below }));
                setFlag(b, bil::Flag::PF, b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { below, nan }));
                setFlag(b, bil::Flag::AF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { below, nan }));
            },
                  true, 7 },
                // fucompp, then fnstsw: C0, C2 and C3, two pops, and the top read.
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 1);
                const bil::Value unordered = b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { top, below });
                b.setState(lift::slots::C0, b.binary(bil::Opcode::Or, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { top, below }), unordered));
                b.setState(lift::slots::C0 + 2, unordered);
                b.setState(lift::slots::C0 + 3, b.binary(bil::Opcode::Or, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { top, below }), unordered));
                b.popState(Stack, 2);
                b.setState(lift::slots::EDX, b.getState(lift::slots::FPUTop));
            },
                  true, 6 },
                // fcom m32, then fnstsw: C0, C2 and C3 of the top against an f32.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, control });
                const bil::Value unordered = b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { top, single });
                b.setState(lift::slots::C0, b.binary(bil::Opcode::Or, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { top, single }), unordered));
                b.setState(lift::slots::C0 + 2, unordered);
                b.setState(lift::slots::C0 + 3, b.binary(bil::Opcode::Or, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { top, single }), unordered));
            },
                  true, 6 },
                // fcomp m64 as a less or equal, and ficom of an i16 and an i32.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { control }, 10, 2);
                const bil::Value wide = b.emit(bil::Opcode::FConvert, bil::Type::F80, { b.convert(bil::Opcode::Bitcast, bil::Type::F64, b.getState(lift::slots::MM + 1)), control });
                setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { b.getStateFromTop(Stack, 0), wide }));
                const bil::Value narrow = b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.convert(bil::Opcode::Truncate, bil::Type::I16, b.getState(lift::slots::ECX)), mode });
                setFlag(b, bil::Flag::ZF, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { b.getStateFromTop(Stack, 0), narrow }));
                const bil::Value integer = b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::EAX), mode });
                setFlag(b, bil::Flag::SF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { b.getStateFromTop(Stack, 0), integer }));
                b.popState(Stack, 1);
            },
                  true, 7 },
                // A NaN pushed and compared with an f32, every way.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                b.pushState(Stack, b.constant80(0xC000000000000000, 0x7FFF));
                const bil::Value nan = b.getStateFromTop(Stack, 0);
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, control });
                setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { nan, single }));
                setFlag(b, bil::Flag::ZF, b.emit(bil::Opcode::FCmpEqual, bil::Type::I1, { nan, single }));
                setFlag(b, bil::Flag::PF, b.emit(bil::Opcode::FCmpUnordered, bil::Type::I1, { nan, single }));
                setFlag(b, bil::Flag::OF, b.emit(bil::Opcode::FCmpLessEqual, bil::Type::I1, { nan, single }));
            },
                  true, 9 },
                // An f32 first and the top second have no comparison in place: the x87
                // compares the top with memory, not memory with the top.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, control }), b.getStateFromTop(Stack, 0) }));
            },
                  false, 0 },
                // fistp m64 as the lifter makes it: the top rounded by RC, then popped.
                { [](bil::Builder& b)
            {
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { b.getState(lift::slots::FPUControl) }, 10, 2);
                const bil::Value rounded = b.emit(bil::Opcode::FRound, bil::Type::F80, { b.getStateFromTop(Stack, 0), mode });
                b.setState(lift::slots::MM, b.emit(bil::Opcode::FloatToInt, bil::Type::I64, { rounded }));
                b.popState(Stack, 1);
            },
                  true, 1 },
                // fist m32 and fist m16, the top left.
                { [](bil::Builder& b)
            {
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { b.getState(lift::slots::FPUControl) }, 10, 2);
                const bil::Value rounded = b.emit(bil::Opcode::FRound, bil::Type::F80, { b.getStateFromTop(Stack, 0), mode });
                b.setState(lift::slots::EAX, b.emit(bil::Opcode::FloatToInt, bil::Type::I32, { rounded }));
                const bil::Value again = b.emit(bil::Opcode::FRound, bil::Type::F80, { b.getStateFromTop(Stack, 0), mode });
                b.setState(lift::slots::ECX, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, b.emit(bil::Opcode::FloatToInt, bil::Type::I16, { again })));
            },
                  true, 2 },
                // fisttp m32, then a pop of two: the top's and the next's.
                { [](bil::Builder& b)
            {
                b.setState(lift::slots::EDX, b.emit(bil::Opcode::FloatToInt, bil::Type::I32, { b.getStateFromTop(Stack, 0) }));
                b.popState(Stack, 2);
            },
                  true, 2 },
                // A NaN pushed and made an i16 by fistp: the integer indefinite.
                { [](bil::Builder& b)
            {
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { b.getState(lift::slots::FPUControl) }, 10, 2);
                b.pushState(Stack, b.constant80(0xC000000000000000, 0x7FFF));
                const bil::Value rounded = b.emit(bil::Opcode::FRound, bil::Type::F80, { b.getStateFromTop(Stack, 0), mode });
                b.setState(lift::slots::EDX, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, b.emit(bil::Opcode::FloatToInt, bil::Type::I16, { rounded })));
                b.popState(Stack, 1);
            },
                  true, 2 },
                // An i64 of the top that no pop follows has no instruction in place.
                { [](bil::Builder& b)
            {
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { b.getState(lift::slots::FPUControl) }, 10, 2);
                b.setState(lift::slots::MM, b.emit(bil::Opcode::FloatToInt, bil::Type::I64, { b.emit(bil::Opcode::FRound, bil::Type::F80, { b.getStateFromTop(Stack, 0), mode }) }));
            },
                  false, 0 },
                // Nor one whose pop has a read of the stack before it.
                { [](bil::Builder& b)
            {
                b.setState(lift::slots::EDX, b.emit(bil::Opcode::FloatToInt, bil::Type::I32, { b.getStateFromTop(Stack, 0) }));
                b.setState(lift::slots::EAX, b.getState(lift::slots::FPUTop));
                b.popState(Stack, 1);
            },
                  false, 0 },
                // The top read between an exchange's two writes, where bIL has it half
                // done: no fxch.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 1);
                b.setStateFromTop(Stack, 1, top);
                const bil::Value between = b.emit(bil::Opcode::FConvert, bil::Type::F32, { b.getStateFromTop(Stack, 0), control });
                b.setStateFromTop(Stack, 0, below);
                b.setState(lift::slots::EDX, b.convert(bil::Opcode::Bitcast, bil::Type::I32, between));
            },
                  false, 0 },
                // Two entries neither of which is the top have no comparison in place.
                { [](bil::Builder& b)
            {
                setFlag(b, bil::Flag::CF, b.emit(bil::Opcode::FCmpLess, bil::Type::I1, { b.getStateFromTop(Stack, 1), b.getStateFromTop(Stack, 2) }));
            },
                  false, 0 },
                // Nor which entries hold a value.
                { [](bil::Builder& b)
            {
                b.setState(lift::slots::EDX, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, b.getState(lift::slots::FPUTags)));
            },
                  false, 0 },
                // The top multiplied by an f32 and an f64, and less them, by an integer of
                // 16 and of 32 bits, and those divided by it: each from memory.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FMul, bil::Type::F80, { b.getStateFromTop(Stack, 0), b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, control }), control }));
                const bil::Value wide = b.convert(bil::Opcode::Bitcast, bil::Type::F64, b.getState(lift::slots::MM + 1));
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FSub, bil::Type::F80, { b.emit(bil::Opcode::FConvert, bil::Type::F80, { wide, control }), b.getStateFromTop(Stack, 0), control }));
            },
                  true, 2 },
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { control }, 10, 2);
                const bil::Value narrow = b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.convert(bil::Opcode::Truncate, bil::Type::I16, b.getState(lift::slots::ECX)), mode });
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FAdd, bil::Type::F80, { b.getStateFromTop(Stack, 0), narrow, control }));
                const bil::Value integer = b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::EAX), mode });
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FDiv, bil::Type::F80, { integer, b.getStateFromTop(Stack, 0), control }));
            },
                  true, 2 },
                // The top less an entry and an entry less the top, written to the top.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FSub, bil::Type::F80, { b.getStateFromTop(Stack, 0), b.getStateFromTop(Stack, 2), control }));
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FSub, bil::Type::F80, { b.getStateFromTop(Stack, 3), b.getStateFromTop(Stack, 0), control }));
            },
                  true, 2 },
                // An entry divided by the top, the top by an entry, written to the entry.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                b.setStateFromTop(Stack, 2, b.emit(bil::Opcode::FDiv, bil::Type::F80, { b.getStateFromTop(Stack, 2), b.getStateFromTop(Stack, 0), control }));
                b.setStateFromTop(Stack, 1, b.emit(bil::Opcode::FDiv, bil::Type::F80, { b.getStateFromTop(Stack, 0), b.getStateFromTop(Stack, 1), control }));
            },
                  true, 2 },
                // faddp: the sum to the entry below, and the top popped.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                b.setStateFromTop(Stack, 1, b.emit(bil::Opcode::FAdd, bil::Type::F80, { b.getStateFromTop(Stack, 1), b.getStateFromTop(Stack, 0), control }));
                b.popState(Stack, 1);
            },
                  true, 2 },
                // The top squared, by one read of it.
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FMul, bil::Type::F80, { top, top, b.getState(lift::slots::FPUControl) }));
            },
                  true, 1 },
                // The top's sign changed and cleared, its square root, and rounded.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FNeg, b.getStateFromTop(Stack, 0)));
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FAbs, b.getStateFromTop(Stack, 0)));
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FSqrt, bil::Type::F80, { b.getStateFromTop(Stack, 0), control }));
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { control }, 10, 2);
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FRound, bil::Type::F80, { b.getStateFromTop(Stack, 0), mode }));
            },
                  true, 4 },
                // fxch st1 and st3, as the lifter makes them, and the other way round.
                { [](bil::Builder& b)
            {
                for (const std::uint32_t other : { 1u, 3u })
                {
                    const bil::Value top = b.getStateFromTop(Stack, 0);
                    const bil::Value below = b.getStateFromTop(Stack, other);
                    b.setStateFromTop(Stack, 0, below);
                    b.setStateFromTop(Stack, other, top);
                }
            },
                  true, 2 },
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 2);
                b.setStateFromTop(Stack, 2, top);
                b.setStateFromTop(Stack, 0, below);
            },
                  true, 1 },
                // fxch st1, then the new top stored as an f32 and popped, as BLACK does.
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 1);
                b.setStateFromTop(Stack, 0, below);
                b.setStateFromTop(Stack, 1, top);
                const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F32, { b.getStateFromTop(Stack, 0), b.getState(lift::slots::FPUControl) });
                b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), single }, 0));
                b.popState(Stack, 1);
            },
                  true, 3 },
                // An entry written with what two others make has no instruction in place.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 1, b.emit(bil::Opcode::FAdd, bil::Type::F80, { b.getStateFromTop(Stack, 2), b.getStateFromTop(Stack, 0), b.getState(lift::slots::FPUControl) }));
            },
                  false, 0 },
                // Nor one computed on an entry below the top.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 1, b.unary(bil::Opcode::FNeg, b.getStateFromTop(Stack, 1)));
            },
                  false, 0 },
                // Nor an entry and the top arithmetic of a 64-bit integer, which fiadd
                // does not take.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { control }, 10, 2);
                const bil::Value wide = b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::MM + 1), mode });
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FAdd, bil::Type::F80, { b.getStateFromTop(Stack, 0), wide, control }));
            },
                  false, 0 },
                // Nor the top rounded in a control word that is not the guest's there.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.constant(bil::Type::I16, 0x037F);
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FAdd, bil::Type::F80, { b.getStateFromTop(Stack, 0), b.getStateFromTop(Stack, 1), control }));
            },
                  false, 0 },
                // Nor half an exchange: the two entries' values as they were, each
                // written where something else is between.
                { [](bil::Builder& b)
            {
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value below = b.getStateFromTop(Stack, 1);
                b.setStateFromTop(Stack, 0, below);
                b.popState(Stack, 1);
                b.setStateFromTop(Stack, 1, top);
            },
                  false, 0 },
                // An f32 and an f64 pushed as the f80s they are, from the registers that
                // hold them.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                b.pushState(Stack, b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, control }));
                b.pushState(Stack, b.emit(bil::Opcode::FConvert, bil::Type::F80, { b.convert(bil::Opcode::Bitcast, bil::Type::F64, b.getState(lift::slots::MM + 1)), control }));
            },
                  true, 2 },
                // One made once and pushed twice is made by each push.
                { [](bil::Builder& b)
            {
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                const bil::Value made = b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, b.getState(lift::slots::FPUControl) });
                b.pushState(Stack, made);
                b.pushState(Stack, made);
            },
                  true, 2 },
                // Signed integers of 32, 64 and 16 bits pushed.
                { [](bil::Builder& b)
            {
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { b.getState(lift::slots::FPUControl) }, 10, 2);
                b.pushState(Stack, b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::EAX), mode }));
                b.pushState(Stack, b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::MM + 1), mode }));
                b.pushState(Stack, b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.convert(bil::Opcode::Truncate, bil::Type::I16, b.getState(lift::slots::ECX)), mode }));
            },
                  true, 3 },
                // Constants pushed bit for bit: pi, and a signaling NaN.
                { [](bil::Builder& b)
            {
                b.pushState(Stack, b.constant80(0xC90FDAA22168C235, 0x4000));
                b.pushState(Stack, b.constant80(0x8000000000000001, 0x7FFF));
            },
                  true, 2 },
                // The top stored as an f32 and as an f64, by one read of it, and popped.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value top = b.getStateFromTop(Stack, 0);
                const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F32, { top, control });
                b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), single }, 0));
                b.setState(lift::slots::MM, b.convert(bil::Opcode::Bitcast, bil::Type::I64, b.emit(bil::Opcode::FConvert, bil::Type::F64, { top, control })));
                b.popState(Stack, 1);
            },
                  true, 3 },
                // An integer pushed, and stored back as an f32: a push, then a read of it.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value mode = b.emit(bil::Opcode::Extract, bil::Type::I32, { control }, 10, 2);
                b.pushState(Stack, b.emit(bil::Opcode::IntToFloat, bil::Type::F80, { b.getState(lift::slots::EAX), mode }));
                const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F32, { b.getStateFromTop(Stack, 0), control });
                b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), single }, 0));
            },
                  true, 2 },
                // An entry below the top stored as an f32 would need it on top.
                { [](bil::Builder& b)
            {
                const bil::Value single = b.emit(bil::Opcode::FConvert, bil::Type::F32, { b.getStateFromTop(Stack, 1), b.getState(lift::slots::FPUControl) });
                b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 1), single }, 0));
            },
                  false, 0 },
                // An entry written with what is no entry has no instruction in place.
                { [](bil::Builder& b)
            {
                const bil::Value lane = b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 0);
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FConvert, bil::Type::F80, { lane, b.getState(lift::slots::FPUControl) }));
            },
                  false, 0 },
                { [](bil::Builder& b)
            {
                b.popState(Stack, 1);
            },
                  true, 1 },
                { [](bil::Builder& b)
            {
                b.popState(Stack, 3);
            },
                  true, 3 },
                { [](bil::Builder& b)
            {
                b.pushState(Stack, b.getStateFromTop(Stack, 0));
                b.pushState(Stack, b.getStateFromTop(Stack, 3));
            },
                  true, 2 },
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 2, b.getStateFromTop(Stack, 0));
                b.setStateFromTop(Stack, 0, b.getStateFromTop(Stack, 0));
            },
                  true, 2 },
                // An entry that holds no value is written, and holds one.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 6, b.getStateFromTop(Stack, 0));
            },
                  true, 1 },
                { [](bil::Builder& b)
            {
                b.pushState(Stack, b.getStateFromTop(Stack, 1));
                b.setStateFromTop(Stack, 3, b.getStateFromTop(Stack, 0));
                b.popState(Stack, 1);
                b.setState(lift::slots::EDX, b.getState(lift::slots::ECX));
            },
                  true, 3 },
                // One read pushed twice is the entry it was only for the first push.
                { [](bil::Builder& b)
            {
                const bil::Value read = b.getStateFromTop(Stack, 0);
                b.pushState(Stack, read);
                b.pushState(Stack, read);
            },
                  false, 0 },
                // An entry written with one that is not the top's would need a register.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 0, b.getStateFromTop(Stack, 2));
            },
                  false, 0 },
                // The stack's top written is no operation from it.
                { [](bil::Builder& b)
            {
                b.popState(Stack, 1);
                b.setState(lift::slots::FPUTop, b.constant(bil::Type::I32, 3));
            },
                  false, 0 },
                // The top negated, in place.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FNeg, b.getStateFromTop(Stack, 0)));
            },
                  true, 1 },
                // fscale: the top scaled by entry 1, exactly.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 0, b.binary(bil::Opcode::FScale, b.getStateFromTop(Stack, 0), b.getStateFromTop(Stack, 1)));
            },
                  true, 1 },
                // fsin as the lifter makes it: the top's sine, and C0 to C3 cleared.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FSin, b.getStateFromTop(Stack, 0)));
                for (std::uint32_t bit = 0; bit < 4; bit++)
                {
                    b.setState(lift::slots::C0 + bit, b.constant(bil::Type::I1, 0));
                }
            },
                  true, 1, true },
                // f2xm1: 2 to the power of the top, less one, rounded by the control word.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value power = b.unary(bil::Opcode::FExp2, b.getStateFromTop(Stack, 0));
                b.setStateFromTop(Stack, 0, b.emit(bil::Opcode::FSub, bil::Type::F80, { power, b.constant80(0x8000000000000000, 0x3FFF), control }));
            },
                  true, 1, true },
                // fptan: the tangent, then 1 pushed, one instruction.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FTan, b.getStateFromTop(Stack, 0)));
                b.pushState(Stack, b.constant80(0x8000000000000000, 0x3FFF));
            },
                  true, 1, true },
                // fsincos: the sine, then the cosine of the same pushed.
                { [](bil::Builder& b)
            {
                const bil::Value angle = b.getStateFromTop(Stack, 0);
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FSin, angle));
                b.pushState(Stack, b.unary(bil::Opcode::FCos, angle));
            },
                  true, 1, true },
                // fyl2x: entry 1 times the top's base 2 logarithm, then the top popped.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value logarithm = b.unary(bil::Opcode::FLog2, b.getStateFromTop(Stack, 0));
                b.setStateFromTop(Stack, 1, b.emit(bil::Opcode::FMul, bil::Type::F80, { b.getStateFromTop(Stack, 1), logarithm, control }));
                b.popState(Stack, 1);
            },
                  true, 1, true },
                // fyl2xp1: of the top plus one.
                { [](bil::Builder& b)
            {
                const bil::Value control = b.getState(lift::slots::FPUControl);
                const bil::Value added = b.emit(bil::Opcode::FAdd, bil::Type::F80, { b.getStateFromTop(Stack, 0), b.constant80(0x8000000000000000, 0x3FFF), control });
                b.setStateFromTop(Stack, 1, b.emit(bil::Opcode::FMul, bil::Type::F80, { b.getStateFromTop(Stack, 1), b.unary(bil::Opcode::FLog2, added), control }));
                b.popState(Stack, 1);
            },
                  true, 1, true },
                // fpatan: entry 1's arctangent over the top, popped.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 1, b.binary(bil::Opcode::FAtan2, b.getStateFromTop(Stack, 1), b.getStateFromTop(Stack, 0)));
                b.popState(Stack, 1);
            },
                  true, 1, true },
                // The tangent with nothing pushed after it has no instruction in place.
                { [](bil::Builder& b)
            {
                b.setStateFromTop(Stack, 0, b.unary(bil::Opcode::FTan, b.getStateFromTop(Stack, 0)));
            },
                  false, 0 },
            } };
            const auto isEntry = [](const Instruction& instruction)
            {
                return instruction.Kind == InstructionKind::Host && instruction.Code >= amd64::codeOf(amd64::Code::CopyEntry) && instruction.Code <= amd64::codeOf(amd64::Code::StoreEntryStatusToMemory);
            };
            const Log log;
            const Marker marker{ .At = 0x11000, .Next = 0x11000, .Hooked = false, .Watched = false };
            std::uint32_t failures = 0;
            for (const Case& made : CaseTable)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                made.Make(b);
                b.jump(0x12000);
                const auto prepared = bil::Interpreter::prepare(block);
                bool held = bil::verify(block) && prepared;
                if (held)
                {
                    const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
                    const auto lowering = lower::lower(source, std::span(&marker, 1), amd64::forms(), AllLoweringOptimizations, log, LoweringCheck::EveryStage, false);
                    held = lowering.has_value() && residesInPlace(source, std::span(&marker, 1), amd64::forms(), AllLoweringOptimizations, log) == made.Resident;
                    if (lowering)
                    {
                        const std::vector<Instruction>& instructions = lowering->Code.Instructions;
                        held = held && lowering->Stack == (made.Resident ? StackResidence::Resident : StackResidence::Stored);
                        held = held && static_cast<std::size_t>(std::ranges::count_if(instructions, isEntry)) == made.Entries;
                        // Resident, the stack is copied nowhere but around a handler's
                        // call: the block is entered and left with it in the host's.
                        const bool calls = std::ranges::any_of(instructions, [](const Instruction& instruction)
                        {
                            return instruction.Kind == InstructionKind::Call;
                        });
                        held = held && (!made.Resident || calls || std::ranges::none_of(instructions, movesStack));
                    }
                    // Without the two, and without forms, it is the context's.
                    const auto plain = lower::lower(source, std::span(&marker, 1), amd64::forms(), DefaultLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Resident) & ~static_cast<LoweringOptimizations>(LoweringOptimization::InPlace), log, LoweringCheck::EveryStage, false);
                    held = held && plain && plain->Stack == StackResidence::Context;
                    // A vendor's, only with Transcendentals; its last bits are the host's.
                    if (made.Vendor)
                    {
                        constexpr LoweringOptimizations Exact = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Transcendentals);
                        held = held && lowering && lowering->Vendor && !residesInPlace(source, std::span(&marker, 1), amd64::forms(), Exact, log);
                    }
                    else
                    {
                        held = held && lowering && !lowering->Vendor && !both.difference(block, start, amd64::forms()).has_value();
                    }
                }
                failures += held ? 0 : 1;
            }
            BJIT_CHECK(failures == 0);

            // Where a hook may run between a read of an entry and what takes it, the
            // entry may be another's by then: the block is stored.
            bil::Block hooked{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(hooked);
            b.setSource(0x11000);
            const bil::Value read = b.getStateFromTop(Stack, 0);
            b.setSource(0x11002);
            b.pushState(Stack, read);
            b.jump(0x12000);
            const auto prepared = bil::Interpreter::prepare(hooked);
            BJIT_CHECK(bil::verify(hooked) && prepared);
            if (prepared)
            {
                const CoverSource source{ .Code = hooked, .Prepared = *prepared, .Target = host };
                const std::array<Marker, 2> passed = { { { .At = 0x11000, .Next = 0x11002, .Hooked = false, .Watched = false }, { .At = 0x11002, .Next = 0x11004, .Hooked = false, .Watched = false } } };
                std::array<Marker, 2> seen = passed;
                seen[1].Hooked = true;
                BJIT_CHECK(residesInPlace(source, passed, amd64::forms(), AllLoweringOptimizations, log));
                BJIT_CHECK(!residesInPlace(source, seen, amd64::forms(), AllLoweringOptimizations, log));
                // Nor without the switch, or without the stubs that carry the stack.
                BJIT_CHECK(!residesInPlace(source, passed, amd64::forms(), AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::InPlace), log));
                BJIT_CHECK(!residesInPlace(source, passed, amd64::forms(), AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Resident), log));
            }
        });

        const TestCase s_CoversLoads("A load's form names the block's landing, where Cover has the block leave with the stop the thread's", []
        {
            const bil::Block block = loadingBlock();
            const auto prepared = bil::Interpreter::prepare(block);
            BJIT_CHECK(bil::verify(block) && prepared);
            if (!prepared)
            {
                return;
            }
            const Host& host = amd64::host(false);
            const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
            const auto covered = cover(source, {}, boundary(host), amd64::forms());
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code, host));
            BJIT_CHECK(covered->GenericForms == 0 && covered->Code.LabelCount == 1);
            // The load's landing stores the status flags the block is entered with.
            constexpr std::string_view expected =
                "  mov.32 v2, guest[v1]:4 faults L0\n"
                "  mov.32 [r15+0x0]:4, v2\n";
            const std::string landed = "L0:\n" + statusStored(3, 0) + "  exit stopped\n";
            BJIT_CHECK(print(covered->Code, host).ends_with(std::string(expected) + linkedExit(0x12000, leaving(0)) + landed));
            // A block without an access has no landing.
            const Sample sample;
            const auto plain = cover(sample.source(), {}, boundary(host), amd64::forms());
            BJIT_CHECK(plain && plain->Code.LabelCount == 0);
            // Through the stages, the address is in a temporary. The linked exit leaves
            // with the guest's control values, as the boundary's copies loaded them, and
            // the landing's with the host's, as every exit through the dispatcher has.
            Log log;
            const auto lowered = lower::lower(source, {}, amd64::forms(), PlainPlaced & ~static_cast<LoweringOptimizations>(LoweringOptimization::Found), log, LoweringCheck::EveryStage, false);
            BJIT_CHECK(lowered);
            if (!lowered)
            {
                return;
            }
            BJIT_CHECK(verify(lowered->Code, host, BlockStage::Placed));
            const std::string text = print(lowered->Code, host);
            // Found, the landing stores the host's flags as it finds them: it restores
            // none, and the block keeps none it was entered with.
            const auto found = lower::lower(source, {}, amd64::forms(), PlainPlaced, log, LoweringCheck::EveryStage, false);
            BJIT_CHECK(found && verify(found->Code, host, BlockStage::Placed));
            if (found)
            {
                const std::string foundText = print(found->Code, host);
                const std::size_t foundLanding = foundText.find("L0:\n");
                BJIT_CHECK(foundLanding != std::string::npos && foundText.find(" = enterflags\n  readflags.64 r8 by ", foundLanding) != std::string::npos);
                BJIT_CHECK(text.find(" = enterflags\n", text.find("L0:\n")) == std::string::npos);
            }
            BJIT_CHECK(text.find("  copy r11, s1\n  mov.32 r8, guest[r11]:4 faults L0\n  copy s2, r8\n") != std::string::npos);
            BJIT_CHECK(text.find(linkedExit(0x12000, leaving(0)) + "L0:\n") != std::string::npos);
            const std::size_t landing = text.find("L0:\n");
            BJIT_CHECK(landing != std::string::npos && text.ends_with("  exit stopped\n"));
            if (landing != std::string::npos)
            {
                // The label, the status bits of the flags still standing there stored
                // through a slot, the host's control values, and the exit.
                BJIT_CHECK(std::ranges::count(std::string_view(text).substr(landing), '\n') == 12);
            }
        });

        const TestCase s_StackStoresUnmarked("A store through the guest's stack pointer marks no page where the marks are the direct translator's, and every other store marks its pages; a store folds its address where it marks nothing, or where its marks are a span's, made after it", []
        {
            const Host& host = amd64::host(false);
            const auto textOf = [&](std::uint32_t facts, bool marks, bool addresses = false)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                b.store(b.binary(bil::Opcode::Add, b.getState(lift::slots::ESP), b.constant(bil::Type::I32, 8)), b.getState(lift::slots::EAX), bil::Ordering::Local, facts);
                b.jump(0x12000);
                BJIT_CHECK(bil::verify(block));
                const auto prepared = bil::Interpreter::prepare(block);
                if (!prepared)
                {
                    return std::string();
                }
                const auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms(), true, false, true, true, false, false, addresses, marks);
                BJIT_CHECK(covered);
                return covered ? print(covered->Code, host) : std::string();
            };
            const auto marked = [](const std::string& text)
            {
                return text.find("mov.8 [") != std::string::npos;
            };
            BJIT_CHECK(!marked(textOf(bil::ThroughStackPointer, true)));
            BJIT_CHECK(marked(textOf(bil::ThroughStackPointer, false)));
            BJIT_CHECK(marked(textOf(0, true)));
            const auto folded = [](const std::string& text)
            {
                const std::size_t at = text.find("guest[");
                return at != std::string::npos && text.substr(at, text.find(']', at) - at).ends_with("+0x8");
            };
            BJIT_CHECK(folded(textOf(bil::ThroughStackPointer, true, true)));
            BJIT_CHECK(!folded(textOf(bil::ThroughStackPointer, false, true)));
            // Marked as the direct translator's: its span's marks, from its base after it.
            BJIT_CHECK(folded(textOf(0, true, true)) && marked(textOf(0, true, true)));
            BJIT_CHECK(!folded(textOf(bil::ThroughStackPointer, true, false)));
        });

        const TestCase s_LoadFormsAgree("amd64's load forms read the guest's memory as the interpreter does, of each integer type", []
        {
            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            constexpr Address Buffer = SyntheticXBE::DataAddress + 0x100;
            store<std::uint64_t>(Buffer, 0x8877665544332211);
            store<std::uint64_t>(Buffer + 8, 0xFFEEDDCCBBAA9988);
            // Made once the guest's memory is placed.
            BothWays both;
            ThreadContext start = startingState();
            start.GPR[lift::slots::ESI] = Buffer;
            // Aligned and not.
            constexpr std::array<std::uint32_t, 3> OffsetTable = { 0, 1, 7 };
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const bil::Ordering ordering : { bil::Ordering::Local, bil::Ordering::Shared })
                {
                    for (const std::uint32_t offset : OffsetTable)
                    {
                        failures += formed(both, start, [&](bil::Builder& b)
                        {
                            const bil::Value address = b.binary(bil::Opcode::Add, b.getState(lift::slots::ESI), b.constant(bil::Type::I32, offset));
                            keep(b, b.load(type, address, ordering), type);
                        })
                                        ? 0
                                        : 1;
                    }
                }
            }
            BJIT_CHECK(failures == 0);
            // A folded address wraps at 4 GB as the guest's: an index scaled past it, and
            // a displacement subtracted below zero.
            ThreadContext wrapping = start;
            wrapping.GPR[lift::slots::ECX] = 0x40000002;
            BJIT_CHECK(formed(both, wrapping, [&](bil::Builder& b)
            {
                const bil::Value scaled = b.binary(bil::Opcode::ShiftLeft, b.getState(lift::slots::ECX), b.constant(bil::Type::I32, 2));
                keep(b, b.load(bil::Type::I32, b.binary(bil::Opcode::Add, scaled, b.constant(bil::Type::I32, Buffer)), bil::Ordering::Shared), bil::Type::I32);
            }));
            wrapping.GPR[lift::slots::EDX] = Buffer + 4;
            BJIT_CHECK(formed(both, wrapping, [&](bil::Builder& b)
            {
                const bil::Value low = b.binary(bil::Opcode::Sub, b.getState(lift::slots::EDX), b.constant(bil::Type::I32, Buffer + 8));
                keep(b, b.load(bil::Type::I32, b.binary(bil::Opcode::Add, low, b.constant(bil::Type::I32, Buffer + 4)), bil::Ordering::Shared), bil::Type::I32);
            }));
            // Two registers fold as one address, one of them scaled or neither, which wraps
            // at 4 GB as the guest's.
            ThreadContext indexed = start;
            indexed.GPR[lift::slots::ECX] = 1;
            const auto scaledLoad = [&](bil::Builder& b)
            {
                const bil::Value scaled = b.binary(bil::Opcode::ShiftLeft, b.getState(lift::slots::ECX), b.constant(bil::Type::I32, 2));
                const bil::Value sum = b.binary(bil::Opcode::Add, b.getState(lift::slots::ESI), scaled);
                keep(b, b.load(bil::Type::I32, b.binary(bil::Opcode::Add, sum, b.constant(bil::Type::I32, 4)), bil::Ordering::Shared), bil::Type::I32);
            };
            BJIT_CHECK(formed(both, indexed, scaledLoad));
            indexed.GPR[lift::slots::EDX] = 0x80000000;
            indexed.GPR[lift::slots::EBX] = Buffer + 0x80000000;
            BJIT_CHECK(formed(both, indexed, [&](bil::Builder& b)
            {
                keep(b, b.load(bil::Type::I32, b.binary(bil::Opcode::Add, b.getState(lift::slots::EDX), b.getState(lift::slots::EBX)), bil::Ordering::Shared), bil::Type::I32);
            }));
            {
                bil::Block folding{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(folding);
                b.setSource(0x11000);
                scaledLoad(b);
                b.jump(0x12000);
                const auto prepared = bil::Interpreter::prepare(folding);
                BJIT_CHECK(prepared);
                const Host& host = amd64::host(false);
                const auto textOf = [&](bool indexes)
                {
                    if (!prepared)
                    {
                        return std::string();
                    }
                    const auto covered = cover({ .Code = folding, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms(), true, false, true, true, false, false, true, false, indexes);
                    return covered ? print(covered->Code, host) : std::string();
                };
                BJIT_CHECK(textOf(true).find("*4+0x4]:4") != std::string::npos && textOf(true).find("shl") == std::string::npos);
                BJIT_CHECK(textOf(false).find("*4+0x4]:4") == std::string::npos);
            }
            // A constant address below 2 GB is the access's alone; one above it a register's.
            const auto constantLoad = [&](std::uint32_t address)
            {
                return [address](bil::Builder& b)
                {
                    keep(b, b.load(bil::Type::I32, b.binary(bil::Opcode::Add, b.constant(bil::Type::I32, address - 4), b.constant(bil::Type::I32, 4)), bil::Ordering::Shared), bil::Type::I32);
                };
            };
            BJIT_CHECK(formed(both, start, constantLoad(Buffer + 4)));
            {
                const Host& host = amd64::host(false);
                const auto textOf = [&](std::uint32_t address, bool absolute)
                {
                    bil::Block constant{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                    bil::Builder b(constant);
                    b.setSource(0x11000);
                    b.setState(lift::slots::EAX, b.load(bil::Type::I32, b.constant(bil::Type::I32, address), bil::Ordering::Shared));
                    b.jump(0x12000);
                    const auto prepared = bil::Interpreter::prepare(constant);
                    if (!prepared)
                    {
                        return std::string();
                    }
                    const auto covered = cover({ .Code = constant, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms(), true, false, true, true, false, false, true, false, true, absolute);
                    return covered ? print(covered->Code, host) : std::string();
                };
                BJIT_CHECK(textOf(Buffer, true).find(std::format("guest[{:#x}]:4", Buffer)) != std::string::npos);
                BJIT_CHECK(textOf(Buffer, false).find(std::format("guest[{:#x}]:4", Buffer)) == std::string::npos);
                BJIT_CHECK(textOf(0x80000000, true).find("guest[0x80000000]") == std::string::npos);
            }
            // What is loaded is the memory's: the same block leaves another value after a store.
            const bil::Block block = loadingBlock();
            BJIT_CHECK(both.agree(block, start, amd64::forms(), AllFormed));
            store<std::uint32_t>(Buffer, 0xA5A5A5A5);
            BJIT_CHECK(both.agree(block, start, amd64::forms(), AllFormed));
            // A device's order is its handler's.
            bil::Block device{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(device);
            b.setSource(0x11000);
            b.setState(lift::slots::EAX, b.load(bil::Type::I32, b.getState(lift::slots::ESI), bil::Ordering::Device));
            b.jump(0x12000);
            BJIT_CHECK(both.agree(device, start, amd64::forms(), AllFormed + 1));
        });

        const TestCase s_CoversStores("A store's form writes the guest's memory, then marks the pages of its first byte and its last", []
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            const bil::Value address = b.getState(lift::slots::ESI);
            b.store(address, b.getState(lift::slots::EAX), bil::Ordering::Shared);
            b.jump(0x12000);
            const auto prepared = bil::Interpreter::prepare(block);
            BJIT_CHECK(bil::verify(block) && prepared);
            if (!prepared)
            {
                return;
            }
            const Host& host = amd64::host(false);
            const auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms());
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code, host));
            BJIT_CHECK(covered->GenericForms == 0 && covered->Code.LabelCount == 1);
            const std::string text = print(covered->Code, host);
            // The map's address is the process's, between the two. The marks' arithmetic
            // leaves the host's flags, the status flags the store's landing stores and the
            // exit leaves by: LEA, SHRX where the processor has it, by a count in a
            // register, and the page added to the map in the mark's address.
            BJIT_CHECK(text.find("  mov.32 guest[v1]:4, v2 faults L0\n  mov.64 v3, 0x") != std::string::npos);
            const bool shifts = HostFeatures::detect().BMI2;
            const std::string expected = shifts ? "  mov.32 v4, 0xc\n"
                                                  "  shrx.64 v5, v1, v4\n"
                                                  "  mov.8 [v3+v5+0x0]:1, 0x1\n"
                                                  "  lea.64 v6, v1, 0x3\n"
                                                  "  shrx.64 v6, v6, v4\n"
                                                  "  mov.8 [v3+v6+0x0]:1, 0x1\n"
                                                : "  copy v4, v1\n"
                                                  "  shr.64 v4, 0xc\n"
                                                  "  mov.8 [v3+v4+0x0]:1, 0x1\n"
                                                  "  lea.64 v5, v1, 0x3\n"
                                                  "  shr.64 v5, 0xc\n"
                                                  "  mov.8 [v3+v5+0x0]:1, 0x1\n";
            const std::string landed = "L0:\n" + statusStored(shifts ? 7 : 6, 0) + "  exit stopped\n";
            BJIT_CHECK(text.ends_with(std::string(expected) + linkedExit(0x12000, leaving(0)) + landed));
        });

        // Which pages of the size bytes from base the ranges written cover.
        std::vector<bool> markedPages(const std::vector<AddressRange>& written, Address base, std::uint32_t size)
        {
            constexpr std::uint32_t PageSize = 0x1000;
            std::vector<bool> marked(size / PageSize, false);
            for (const AddressRange& range : written)
            {
                for (std::uint64_t at = range.Start; at < std::uint64_t{ range.Start } + range.Size; at += PageSize)
                {
                    if (at >= base && at - base < size)
                    {
                        marked[static_cast<std::size_t>((at - base) / PageSize)] = true;
                    }
                }
            }
            return marked;
        }

        const TestCase s_StoreFormsAgree("amd64's store forms write the guest's memory and mark its pages as the interpreter does, of each integer type", []
        {
            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            constexpr Address Base = 0x40000000;
            constexpr std::uint32_t Size = 0x4000;
            BJIT_CHECK(recompiler.reserveGuestMemoryAt(Base, 0x10000));
            BJIT_CHECK(recompiler.commitGuestMemory(Base, Size));
            BJIT_CHECK(recompiler.trackGuestWrites(Base, Size));
            const std::vector<std::byte> initial(Size, std::byte{ 0xC3 });
            std::memcpy(toPointer<void>(Base), initial.data(), Size);
            // Made once the guest's memory is placed.
            BothWays both;
            std::uint32_t changed = 0;
            std::uint32_t marked = 0;
            std::vector<AddressRange> written;
            both.observe([&]
            {
                // The memory's bytes, and the pages marked since it was last asked. The
                // memory is put back as it was, which marks nothing.
                BothWays::Left left{ .Memory = std::vector<std::byte>(Size), .Marked = {} };
                std::memcpy(left.Memory.data(), toPointer<const void>(Base), Size);
                changed += left.Memory != initial ? 1 : 0;
                written.clear();
                BJIT_CHECK(recompiler.takeGuestWrites(Base, Size, written));
                marked += written.empty() ? 0 : 1;
                left.Marked = markedPages(written, Base, Size);
                std::memcpy(toPointer<void>(Base), initial.data(), Size);
                return left;
            });
            ThreadContext start = startingState();
            start.GPR[lift::slots::ESI] = Base + 0x1000;
            // Within a page, at its last bytes and into the next, and at the next's first.
            constexpr std::array<std::uint32_t, 4> OffsetTable = { 0x10, 0xFFD, 0xFFF, 0x1000 };
            constexpr std::array<std::uint64_t, 3> StoredTable = { 0, 0x8877665544332211, 0xFFFFFFFFFFFFFFFF };
            std::uint32_t cases = 0;
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const bil::Ordering ordering : { bil::Ordering::Local, bil::Ordering::Shared })
                {
                    for (const std::uint32_t offset : OffsetTable)
                    {
                        for (const std::uint64_t value : StoredTable)
                        {
                            cases++;
                            failures += formed(both, start, [&](bil::Builder& b)
                            {
                                const bil::Value address = b.binary(bil::Opcode::Add, b.getState(lift::slots::ESI), b.constant(bil::Type::I32, offset));
                                b.store(address, b.constant(type, cut(value, type)), ordering);
                            })
                                            ? 0
                                            : 1;
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0);
            // Each way stored, and marked: what agreed was not nothing. The interpreter's,
            // and the lowered block's with every optimization, with those the process
            // starts with, and with forms alone.
            BJIT_CHECK(changed == cases * 4 && marked == cases * 4);
            // A device's order is its handler's.
            bil::Block device{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(device);
            b.setSource(0x11000);
            const bil::Value address = b.getState(lift::slots::ESI);
            b.store(address, b.getState(lift::slots::EAX), bil::Ordering::Device);
            b.jump(0x12000);
            BJIT_CHECK(both.agree(device, start, amd64::forms(), AllFormed + 1));
        });

        const TestCase s_VectorMemoryFormsAgree("amd64's forms of f32, f64 and v128 loads and stores, and of a v128's i32 and i64 lanes, leave what the interpreter leaves, memory and marks too", []
        {
            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build()).value()));
            constexpr Address Base = 0x40000000;
            constexpr std::uint32_t Size = 0x4000;
            BJIT_CHECK(recompiler.reserveGuestMemoryAt(Base, 0x10000));
            BJIT_CHECK(recompiler.commitGuestMemory(Base, Size));
            BJIT_CHECK(recompiler.trackGuestWrites(Base, Size));
            std::vector<std::byte> initial(Size);
            for (std::uint32_t at = 0; at < Size; at++)
            {
                initial[at] = static_cast<std::byte>(at * 7 + 3);
            }
            std::memcpy(toPointer<void>(Base), initial.data(), Size);
            // Made once the guest's memory is placed.
            BothWays both;
            std::vector<AddressRange> written;
            both.observe([&]
            {
                BothWays::Left left{ .Memory = std::vector<std::byte>(Size), .Marked = {} };
                std::memcpy(left.Memory.data(), toPointer<const void>(Base), Size);
                written.clear();
                BJIT_CHECK(recompiler.takeGuestWrites(Base, Size, written));
                left.Marked = markedPages(written, Base, Size);
                std::memcpy(toPointer<void>(Base), initial.data(), Size);
                return left;
            });
            ThreadContext start = startingState();
            start.GPR[lift::slots::ESI] = Base + 0x1000;
            for (std::size_t byte = 0; byte < 16; byte++)
            {
                start.XMM[0][byte] = static_cast<std::uint8_t>(0x1D * byte + 0x81);
            }
            // Within a page, across its end, and at the next's first byte.
            constexpr std::array<std::uint32_t, 4> OffsetTable = { 0x10, 0xFF9, 0xFFF, 0x1000 };
            std::uint32_t failures = 0;
            const auto run = [&](const std::function<void(bil::Builder&, bil::Value)>& build, std::uint32_t offset)
            {
                failures += formed(both, start, [&](bil::Builder& b)
                {
                    build(b, b.binary(bil::Opcode::Add, b.getState(lift::slots::ESI), b.constant(bil::Type::I32, offset)));
                })
                                ? 0
                                : 1;
            };
            for (const std::uint32_t offset : OffsetTable)
            {
                for (const bil::Ordering ordering : { bil::Ordering::Local, bil::Ordering::Shared })
                {
                    // A whole register loaded and stored; an f32 loaded into a lane and a
                    // lane stored.
                    run([&](bil::Builder& b, bil::Value address)
                    {
                        b.setState(lift::slots::XMM + 1, b.load(bil::Type::V128, address, ordering));
                        const bil::Value single = b.load(bil::Type::F32, address, ordering);
                        b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM + 2), single }, 0));
                    }, offset);
                    run([&](bil::Builder& b, bil::Value address)
                    {
                        b.store(address, b.getState(lift::slots::XMM), ordering);
                    }, offset);
                    // An f64 loaded, and stored 5 bytes on.
                    run([&](bil::Builder& b, bil::Value address)
                    {
                        b.store(b.binary(bil::Opcode::Add, address, b.constant(bil::Type::I32, 5)), b.load(bil::Type::F64, address, ordering), ordering);
                    }, offset);
                    run([&](bil::Builder& b, bil::Value address)
                    {
                        b.store(address, b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::F32x4, { b.getState(lift::slots::XMM) }, 2), ordering);
                    }, offset);
                    // As the lifter has a load of 4 bytes and of 8 to a register: into a
                    // zero vector; and of 8 into a register's low or high half.
                    run([&](bil::Builder& b, bil::Value address)
                    {
                        const bil::Value zero = b.constant(bil::Type::V128, 0);
                        b.setState(lift::slots::XMM + 1, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::I32x4, { zero, b.load(bil::Type::I32, address, ordering) }, 0));
                        const bil::Value quadword = b.load(bil::Type::I64, address, ordering);
                        b.setState(lift::slots::XMM + 2, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::I64x2, { zero, quadword }, 0));
                        b.setState(lift::slots::XMM + 3, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::I64x2, { b.getState(lift::slots::XMM), quadword }, 0));
                        b.setState(lift::slots::XMM + 4, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::I64x2, { b.getState(lift::slots::XMM), quadword }, 1));
                        b.setState(lift::slots::XMM + 5, b.vector(bil::Opcode::InsertLane, bil::LaneFormat::I32x4, { b.getState(lift::slots::XMM), b.getState(lift::slots::EAX) }, 0));
                        // The zero itself, where a form reads it from a register.
                        b.setState(lift::slots::XMM + 6, zero);
                    }, offset);
                }
            }
            // Each i32 and i64 lane to a general register.
            for (std::uint64_t lane = 0; lane < 4; lane++)
            {
                failures += formed(both, start, [&](bil::Builder& b)
                {
                    const bil::Value whole = b.getState(lift::slots::XMM);
                    keep(b, b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::I32x4, { whole }, lane), bil::Type::I32);
                    b.setState(lift::slots::MM + 1, b.vector(bil::Opcode::ExtractLane, bil::LaneFormat::I64x2, { whole }, lane / 2));
                })
                                ? 0
                                : 1;
            }
            BJIT_CHECK(failures == 0);
        });

        // edx = 1, then a branch on ZF: to 0x12000 where it is set, to 0x11002 otherwise.
        bil::Block branchingBlock()
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 1));
            b.branch(flagOf(b, bil::Flag::ZF), 0x12000, 0x11002);
            return block;
        }

        // edx = 1, an exit to 0x12000 where ZF is set, then edx = 2 and a jump to 0x13000.
        bil::Block leavingBlock()
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 1));
            b.exitIf(flagOf(b, bil::Flag::ZF), 0x12000);
            b.setSource(0x11002);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 2));
            b.jump(0x13000);
            return block;
        }

        const TestCase s_CoversBranches("A branch's form and an exitif's jump over a linked exit where the condition is clear", []
        {
            const Host& host = amd64::host(false);
            const auto textOf = [&](const bil::Block& block) -> std::string
            {
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
                const auto covered = cover(source, {}, boundary(host), amd64::forms());
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0 && covered->Code.LabelCount == 1);
                // Through the stages, the block holds placed too.
                Log log;
                const auto lowered = lower::lower(source, {}, amd64::forms(), PlainBoundary, log, LoweringCheck::EveryStage, false);
                BJIT_CHECK(lowered && verify(lowered->Code, host, BlockStage::Placed));
                return covered ? print(covered->Code, host) : std::string();
            };
            // ZF is read where it is, in the status flags the block is entered with: the
            // jump over the exit is where it is clear, and each exit leaves with them.
            const std::string branching = textOf(branchingBlock());
            const std::size_t jumped = branching.find("  jne L0 by f0\n");
            BJIT_CHECK(jumped != std::string::npos && !branching.contains("test."));
            if (jumped != std::string::npos)
            {
                const std::string_view rest = std::string_view(branching).substr(branching.find('\n', jumped) + 1);
                BJIT_CHECK(rest == linkedExit(0x12000, leaving(0)) + "L0:\n" + linkedExit(0x11002, leaving(0)));
            }
            const std::string exiting = textOf(leavingBlock());
            BJIT_CHECK(exiting.find("  jne L0 by f0\n" + linkedExit(0x12000, leaving(0)) + "L0:\n  mov.32 v") != std::string::npos);
            BJIT_CHECK(exiting.ends_with(linkedExit(0x13000, leaving(0))));
        });

        const TestCase s_BranchFormsAgree("amd64's branch and exitif forms leave the block where the interpreter does, with what it had done by then", []
        {
            BothWays both;
            const ThreadContext clear = startingState();
            ThreadContext set = clear;
            set.EFLAGS |= 0x40;
            std::uint32_t ways = 0;
            for (const bil::Block& block : { branchingBlock(), leavingBlock() })
            {
                BJIT_CHECK(bil::verify(block));
                for (const ThreadContext& start : { clear, set })
                {
                    BJIT_CHECK(both.agree(block, start, amd64::forms(), AllFormed));
                    // The same block by the generic form alone is what both stand on.
                    BJIT_CHECK(both.agree(block, start, FormTable{}, static_cast<std::uint32_t>(block.Operations.size())));
                    // Where it left, and what it had done, are the way's own: the
                    // interpreter's, which the lowered code agreed with.
                    const auto prepared = bil::Interpreter::prepare(block);
                    BJIT_CHECK(prepared);
                    if (prepared)
                    {
                        bil::Interpreter interpreter;
                        ThreadContext context = start;
                        const bil::BlockExit exit = interpreter.run(*prepared, &context);
                        const bool zero = (start.EFLAGS & 0x40) != 0;
                        const bool branches = block.Operations.back().Code == bil::Opcode::Branch;
                        const Address otherwise = branches ? 0x11002 : 0x13000;
                        BJIT_CHECK(exit.Kind == bil::ExitKind::Jump && exit.Target == (zero ? 0x12000 : otherwise));
                        BJIT_CHECK(context.GPR[lift::slots::EDX] == (zero || branches ? 1u : 2u));
                        ways++;
                    }
                }
            }
            BJIT_CHECK(ways == 4);
        });

        // What a block adds between a condition and what reads it, and how it reads the
        // condition and ends.
        using ConditionUse = void (*)(bil::Builder&, bil::Value);

        // Nothing; what leaves the host's flags, a constant to EBX; and what writes them,
        // the condition to ZF and a sum to EBX.
        constexpr std::array<ConditionUse, 4> ConditionBetweenTable = {
            [](bil::Builder&, bil::Value)
        {
        },
            [](bil::Builder& b, bil::Value)
        {
            b.setState(lift::slots::EBX, b.constant(bil::Type::I32, 7));
        },
            [](bil::Builder& b, bil::Value condition)
        {
            setFlag(b, bil::Flag::ZF, condition);
        },
            [](bil::Builder& b, bil::Value)
        {
            b.setState(lift::slots::EBX, b.binary(bil::Opcode::Xor, b.getState(lift::slots::EBX), b.constant(bil::Type::I32, 1)));
        }
        };

        // The ways a block reads a condition: a branch, an exitif, a faultif and a select
        // of it, and of its complement, and a branch of that one's.
        constexpr std::array<ConditionUse, 8> ConditionReadTable = {
            [](bil::Builder& b, bil::Value condition)
        {
            b.branch(condition, 0x12000, 0x11002);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            b.exitIf(condition, 0x12000);
            b.setSource(0x11002);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 2));
            b.jump(0x13000);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            b.faultIf(condition, FaultKind::Arithmetic);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 2));
            b.jump(0x13000);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            const bil::Value whenSet = b.getState(lift::slots::ESI);
            const bil::Value otherwise = b.getState(lift::slots::EDI);
            b.setState(lift::slots::EDX, b.select(condition, whenSet, otherwise));
            b.jump(0x13000);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            b.branch(b.unary(bil::Opcode::Not, condition), 0x12000, 0x11002);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            const bil::Value clear = b.unary(bil::Opcode::Not, condition);
            b.exitIf(clear, 0x12000);
            b.setSource(0x11002);
            // The complement's own register too, after a read of the flags it is in.
            b.setState(lift::slots::EDX, b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, clear));
            b.jump(0x13000);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            const bil::Value clear = b.unary(bil::Opcode::Not, condition);
            const bil::Value whenSet = b.getState(lift::slots::ESI);
            const bil::Value otherwise = b.getState(lift::slots::EDI);
            b.setState(lift::slots::EDX, b.select(clear, whenSet, otherwise));
            b.jump(0x13000);
        },
            [](bil::Builder& b, bil::Value condition)
        {
            b.branch(b.unary(bil::Opcode::Not, b.unary(bil::Opcode::Not, condition)), 0x12000, 0x11002);
        }
        };

        // The operations that leave a condition in the host's flags: the comparisons, of
        // EAX with ECX, and the carries and overflows, of them with CF.
        constexpr std::array<bil::Opcode, 10> ConditionTable = { bil::Opcode::Equal, bil::Opcode::NotEqual, bil::Opcode::LessUnsigned, bil::Opcode::LessEqualUnsigned, bil::Opcode::LessSigned, bil::Opcode::LessEqualSigned, bil::Opcode::AddCarry, bil::Opcode::AddOverflow, bil::Opcode::SubBorrow, bil::Opcode::SubOverflow };

        // A block that makes a condition of EAX and ECX by code, adds what between does,
        // and reads the condition as reads does.
        bil::Block conditionBlock(bil::Opcode code, ConditionUse between, ConditionUse reads)
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            const bil::Value left = b.getState(lift::slots::EAX);
            const bil::Value right = b.getState(lift::slots::ECX);
            const bool carried = bil::info(code).Shape == bil::Shape::Flag;
            const bil::Value condition = carried ? b.flag(code, left, right, flagOf(b, bil::Flag::CF)) : b.compare(code, left, right);
            between(b, condition);
            reads(b, condition);
            return block;
        }

        const TestCase s_TakesImmediates("A form takes a constant as its instruction's immediate where the instruction holds one, and a constant read only so has no register", []
        {
            // EAX and 4 added, compared with 7, and 9 stored at the sum; ECX set to the
            // 4, which that form reads from a register.
            const auto blockOf = [](bool shared)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value four = b.constant(bil::Type::I32, 4);
                const bil::Value sum = b.binary(bil::Opcode::Add, b.getState(lift::slots::EAX), four);
                setFlag(b, bil::Flag::ZF, b.compare(bil::Opcode::Equal, sum, b.constant(bil::Type::I32, 7)));
                b.store(sum, b.constant(bil::Type::I32, 9), bil::Ordering::Local);
                if (shared)
                {
                    b.setState(lift::slots::ECX, four);
                }
                b.jump(0x12000);
                return block;
            };
            const Host& host = amd64::host(false);
            const auto textOf = [&](const bil::Block& block, bool immediates) -> std::string
            {
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms(), true, false, immediates);
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0);
                return covered ? print(covered->Code, host) : std::string();
            };
            const auto has = [](const std::string& text, std::string_view part)
            {
                return text.find(part) != std::string::npos;
            };
            const std::string taken = textOf(blockOf(false), true);
            // f0 is the status flags the block is entered with. The sum's flags are no
            // one's: a LEA.
            BJIT_CHECK(has(taken, "  lea.32 v2, v1, 0x4\n") && has(taken, " = cmp.32 v2, 0x7\n") && has(taken, "  mov.32 guest[v2]:4, 0x9 faults L0\n"));
            BJIT_CHECK(!has(taken, ", 0x4\n  copy") && !has(taken, "mov.32 v1, 0x4"));
            // Without, each constant is loaded first.
            const std::string loaded = textOf(blockOf(false), false);
            BJIT_CHECK(has(loaded, "  mov.32 v1, 0x4\n") && has(loaded, "  lea.32 v3, v2, v1\n") && !has(loaded, "  lea.32 v3, v2, 0x4\n"));
            // One that another form reads from a register is loaded, and still taken as
            // an immediate where it may be.
            const std::string shared = textOf(blockOf(true), true);
            BJIT_CHECK(has(shared, "  mov.32 v1, 0x4\n") && has(shared, "  lea.32 v3, v2, 0x4\n"));
            // A shift's constant count is the shift's own, with no register either; one
            // of 1 to 3 bits left is an address's scale, a LEA.
            const auto shiftedBy = [&](std::uint32_t bits)
            {
                bil::Block shifted{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder shifting(shifted);
                shifting.setSource(0x11000);
                shifting.setState(lift::slots::ECX, shifting.binary(bil::Opcode::ShiftLeft, shifting.getState(lift::slots::EAX), shifting.constant(bil::Type::I32, bits)));
                shifting.jump(0x12000);
                return textOf(shifted, true);
            };
            const std::string count = shiftedBy(5);
            BJIT_CHECK(has(count, "  shl.32 v") && has(count, ", 0x5\n") && count.find(", 0x5\n") == count.rfind(", 0x5\n"));
            const std::string scaled = shiftedBy(3);
            BJIT_CHECK(has(scaled, "  lea scaled.32 v2, v1, 0x3\n") && !has(scaled, "shl."));

            // A borrow and an overflow with none carried in are a cmp's and an add's
            // flags; with one, the bt and the instruction that takes it in.
            const auto carrying = [](bool carried)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value eax = b.getState(lift::slots::EAX);
                const bil::Value in = carried ? flagOf(b, bil::Flag::CF) : b.constant(bil::Type::I1, 0);
                setFlag(b, bil::Flag::CF, b.flag(bil::Opcode::SubBorrow, eax, b.constant(bil::Type::I32, 5), in));
                setFlag(b, bil::Flag::OF, b.flag(bil::Opcode::AddOverflow, eax, b.getState(lift::slots::ECX), in));
                b.jump(0x12000);
                return block;
            };
            const std::string none = textOf(carrying(false), true);
            BJIT_CHECK(has(none, " = cmp.32 v1, 0x5\n") && has(none, " = add.32 ") && !has(none, "bt.32") && !has(none, "sbb.32") && !has(none, "adc.32"));
            const std::string in = textOf(carrying(true), true);
            BJIT_CHECK(has(in, "bt.32") && has(in, " = sbb.32 ") && has(in, ", 0x5\n") && has(in, " = adc.32 "));
            const std::string plain = textOf(carrying(false), false);
            BJIT_CHECK(has(plain, "bt.32") && has(plain, " = sbb.32 ") && has(plain, " = adc.32 "));
        });

        const TestCase s_PassingFlagsAgree("The flags of a shift, a rotate and a bit test by a constant are the host instruction's on the flags before, as the interpreter's", []
        {
            BothWays both;
            // Each of 32 bits, on EAX and a constant, the flags before the context's.
            const auto blockOf = [](bil::FlagsKind kind, std::uint32_t constant)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value value = b.getState(lift::slots::EAX);
                const bil::Value other = b.constant(bil::Type::I32, constant);
                const bil::Value before = b.getState(lift::slots::Status);
                b.setState(lift::slots::Status, b.flagsOf(kind, { value, other }, bil::definitionOf(kind).TakesFlags ? std::optional(before) : std::nullopt));
                b.jump(0x12000);
                return block;
            };
            constexpr std::array<bil::FlagsKind, 6> ConstantKindTable = { bil::FlagsKind::ShiftLeft, bil::FlagsKind::ShiftRight, bil::FlagsKind::ShiftRightArithmetic, bil::FlagsKind::RotateLeft, bil::FlagsKind::RotateRight, bil::FlagsKind::BitTest };
            constexpr std::array<std::uint32_t, 4> ConstantTable = { 1, 7, 31, 33 };
            constexpr std::array<std::uint32_t, 5> ValueTable = { 0, 1, 0x80000000, 0xFFFFFFFF, 0x12345678 };
            // No status bit set, and all of them.
            constexpr std::array<std::uint32_t, 2> BeforeTable = { 0x202, 0x202 | bil::StatusMask };
            const auto run = [&](const bil::Block& block, std::uint32_t value)
            {
                for (const std::uint32_t before : BeforeTable)
                {
                    ThreadContext start = startingState();
                    start.EFLAGS = before;
                    start.GPR[lift::slots::EAX] = value;
                    const std::optional<std::string> difference = both.difference(block, start, amd64::forms(), AllFormed);
                    if (difference)
                    {
                        std::fputs(std::format("{:08X} before {:03X}: {}\n{}\n", value, before, *difference, bil::print(block)).c_str(), stderr);
                    }
                    BJIT_CHECK(!difference);
                }
            };
            for (const bil::FlagsKind kind : ConstantKindTable)
            {
                for (const std::uint32_t constant : ConstantTable)
                {
                    const bil::Block block = blockOf(kind, constant);
                    for (const std::uint32_t value : ValueTable)
                    {
                        run(block, value);
                    }
                }
            }
            // With the shift's or the rotate's value too, which leaves the flags of the
            // same instruction, where the forms fuse.
            constexpr std::array<std::pair<bil::Opcode, bil::FlagsKind>, 5> ValuedTable = { { { bil::Opcode::ShiftLeft, bil::FlagsKind::ShiftLeft }, { bil::Opcode::ShiftRight, bil::FlagsKind::ShiftRight }, { bil::Opcode::ShiftRightArithmetic, bil::FlagsKind::ShiftRightArithmetic }, { bil::Opcode::RotateLeft, bil::FlagsKind::RotateLeft }, { bil::Opcode::RotateRight, bil::FlagsKind::RotateRight } } };
            const auto valuedOf = [](bil::Opcode code, bil::FlagsKind kind, std::uint32_t constant)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const bil::Value value = b.getState(lift::slots::EAX);
                const bil::Value count = b.constant(bil::Type::I32, constant);
                const bil::Value before = b.getState(lift::slots::Status);
                b.setState(lift::slots::EAX, b.binary(code, value, count));
                b.setState(lift::slots::Status, b.flagsOf(kind, { value, count }, before));
                b.jump(0x12000);
                return block;
            };
            for (const auto& [code, kind] : ValuedTable)
            {
                for (const std::uint32_t constant : ConstantTable)
                {
                    const bil::Block block = valuedOf(code, kind, constant);
                    for (const std::uint32_t value : ValueTable)
                    {
                        run(block, value);
                    }
                }
            }
            const bil::Block rotated = valuedOf(bil::Opcode::RotateLeft, bil::FlagsKind::RotateLeft, 3);
            const auto prepared = bil::Interpreter::prepare(rotated);
            BJIT_CHECK(prepared);
            if (prepared)
            {
                const auto covered = cover({ .Code = rotated, .Prepared = *prepared, .Target = amd64::host(false) }, {}, boundary(amd64::host(false)), amd64::forms(), true, false, true, true);
                BJIT_CHECK(covered);
                if (!covered)
                {
                    return;
                }
                const std::string text = print(covered->Code, amd64::host(false));
                BJIT_CHECK(text.find("rol passing.32") != std::string::npos && text.find("  rol.32") == std::string::npos);
            }
        });

        const TestCase s_FusesFlags("A carry, an overflow and a comparison with zero read the flags of the instruction that computed what they are of, where it computes in the type's own bits", []
        {
            // A sum or a conjunction of two registers of the type, with its carry, its
            // overflow and its zero flag as the lift has them.
            const auto blockOf = [](bil::Opcode code, bil::Type type)
            {
                bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                bil::Builder b(block);
                b.setSource(0x11000);
                const auto narrowed = [&](bil::Value value)
                {
                    return type == bil::Type::I32 ? value : b.convert(bil::Opcode::Truncate, type, value);
                };
                const bil::Value left = narrowed(b.getState(lift::slots::EAX));
                const bil::Value right = narrowed(b.getState(lift::slots::ECX));
                const bil::Value result = b.binary(code, left, right);
                b.setState(lift::slots::EAX, type == bil::Type::I32 ? result : b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, result));
                const bil::Value flags = code == bil::Opcode::Add ? b.flagsOf(bil::FlagsKind::Add, { left, right }) : b.flagsOf(bil::FlagsKind::Logic, { result });
                b.setState(lift::slots::Status, flags);
                // Below, overflow and equal, by their Jcc numbers.
                b.exitIf(b.condition(0x2, flags), 0x13000);
                b.exitIf(b.condition(0x0, flags), 0x14000);
                b.branch(b.condition(0x4, flags), 0x12000, 0x11002);
                return block;
            };
            const Host& host = amd64::host(false);
            const auto textOf = [&](const bil::Block& block, bool fused) -> std::string
            {
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const auto covered = cover({ .Code = block, .Prepared = *prepared, .Target = host }, {}, boundary(host), amd64::forms(), true, false, true, fused);
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0);
                return covered ? print(covered->Code, host) : std::string();
            };
            const auto count = [](const std::string& text, std::string_view part)
            {
                std::size_t found = 0;
                for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size()))
                {
                    found++;
                }
                return found;
            };
            const auto has = [](const std::string& text, std::string_view part)
            {
                return text.find(part) != std::string::npos;
            };
            // One add, whose flags each read is by.
            const std::string fused = textOf(blockOf(bil::Opcode::Add, bil::Type::I32), true);
            BJIT_CHECK(count(fused, "add.32") == 1 && has(fused, "  f4 = add.32 v3, v2\n") && count(fused, " by f4\n") == 7);
            // Without, the sum once for its value, a LEA, and once for its flags.
            const std::string apart = textOf(blockOf(bil::Opcode::Add, bil::Type::I32), false);
            BJIT_CHECK(count(apart, "add.32") == 1 && has(apart, "  lea.32 v3, v1, v2\n") && has(apart, "  f4 = add.32 v5, v2\n"));
            // An i8's is computed in its own bits where fused, an add's and an and's.
            const std::string narrow = textOf(blockOf(bil::Opcode::Add, bil::Type::I8), true);
            BJIT_CHECK(count(narrow, "add.") == 1 && has(narrow, "  f6 = add.8 v5, v4\n"));
            const std::string conjunction = textOf(blockOf(bil::Opcode::And, bil::Type::I8), true);
            BJIT_CHECK(count(conjunction, "and.") == 1 && has(conjunction, "  f6 = and.8 v5, v4\n") && !has(conjunction, "test."));
            // Without, the and in 32 bits and a test of its result in 8.
            const std::string tested = textOf(blockOf(bil::Opcode::And, bil::Type::I8), false);
            BJIT_CHECK(has(tested, "  and.32 v5, v4\n") && has(tested, "  f7 = test.8 v5, v5\n"));
        });

        const TestCase s_CoversConditions("A branch's form, an exitif's and a select's read a condition from the flags register its form left, and Settle keeps the read or tests the form's value", []
        {
            const Host& host = amd64::host(false);
            const Boundary edge = boundary(host);
            // What the block is covered, demanded or plain, and settled kept or plain, with
            // as many reads kept and tested and values made.
            const auto textOf = [&](const bil::Block& block, bool demanded, std::optional<bool> kept, std::uint32_t keeps, std::uint32_t tests, std::uint32_t makes = 0) -> std::string
            {
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
                auto covered = cover(source, {}, edge, amd64::forms(), demanded);
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0);
                if (!covered || !kept)
                {
                    return covered ? print(covered->Code, host) : std::string();
                }
                const auto settled = settle(std::move(covered->Code), host, *kept);
                BJIT_CHECK(settled && verify(settled->Code, host, BlockStage::Settled) && settled->Kept == keeps && settled->Tested == tests && settled->Made == makes);
                return settled ? print(settled->Code, host) : std::string();
            };
            constexpr bool Plain = false;
            constexpr bool Demanded = true;
            // The block leaves the status flags it entered with, which no instruction of
            // it computes: covered, it leaves by them; settled, they are read where they
            // are the host's and written back before each exit.
            const std::string leaves = linkedExit(0x12000, leaving(0)) + "L0:\n" + linkedExit(0x11002, leaving(0));
            const auto restored = [](std::uint32_t whole)
            {
                const std::string status = std::format("  writeflags.64 v{}\n  leaveflags\n", whole);
                return linkedExit(0x12000, status) + "L0:\n" + linkedExit(0x11002, status);
            };
            // The branch goes on at its label where the comparison is clear: by the
            // opposite condition, of the comparison's flags.
            const bil::Block branching = conditionBlock(bil::Opcode::LessSigned, ConditionBetweenTable[0], ConditionReadTable[0]);
            const std::string compared =
                "  mov.32 v4, 0x0\n"
                "  f3 = cmp.32 v1, v2\n"
                "  setl.8 v4\n";
            BJIT_CHECK(textOf(branching, Plain, std::nullopt, 0, 0).ends_with(compared + "  jnl L0 by f3\n" + leaves));
            BJIT_CHECK(textOf(branching, Plain, true, 1, 0, 1).ends_with(compared + "  jnl L0 by f3\n" + restored(5)));
            // With the flags plain, the comparison's value is tested, for where it is clear.
            BJIT_CHECK(textOf(branching, Plain, false, 0, 1, 1).ends_with(compared + "  test.32 v4, v4\n  je L0\n" + restored(5)));
            // A constant moved to a home between leaves the flags; a bit moved to one
            // writes them.
            const bil::Block moving = conditionBlock(bil::Opcode::LessSigned, ConditionBetweenTable[1], ConditionReadTable[0]);
            const bil::Block storing = conditionBlock(bil::Opcode::LessSigned, ConditionBetweenTable[2], ConditionReadTable[0]);
            BJIT_CHECK(textOf(moving, Plain, true, 1, 0, 1).ends_with("  jnl L0 by f3\n" + restored(6)));
            BJIT_CHECK(textOf(storing, Plain, true, 0, 1, 2).ends_with("  test.32 v4, v4\n  je L0\n" + restored(12)));
            // A complement's read is the same flags' by the opposite condition: the
            // branch on it jumps where the comparison is set. Its own register is set
            // by a read of them.
            const bil::Block complementing = conditionBlock(bil::Opcode::LessSigned, ConditionBetweenTable[0], ConditionReadTable[4]);
            BJIT_CHECK(textOf(complementing, Plain, std::nullopt, 0, 0).ends_with(compared + "  mov.32 v5, 0x0\n  setnl.8 v5 by f3\n  jl L0 by f3\n" + leaves));
            BJIT_CHECK(textOf(complementing, Plain, false, 0, 2, 1).ends_with("  test.32 v4, v4\n  sete.8 v5\n  test.32 v4, v4\n  jne L0\n" + restored(6)));
            // A select moves by the condition itself.
            const bil::Block selecting = conditionBlock(bil::Opcode::LessEqualUnsigned, ConditionBetweenTable[0], ConditionReadTable[3]);
            BJIT_CHECK(textOf(selecting, Plain, std::nullopt, 0, 0).find("  cmovbe.32 v7, v5 by f3\n") != std::string::npos);
            BJIT_CHECK(textOf(selecting, Plain, false, 0, 1, 1).find("  test.32 v4, v4\n  cmovne.32 v7, v5\n") != std::string::npos);

            // Demanded, a comparison only a branch reads has no register: the flags are
            // all of it.
            const std::string flagged = "  f3 = cmp.32 v1, v2\n";
            const std::string covered = textOf(branching, Demanded, std::nullopt, 0, 0);
            BJIT_CHECK(covered.ends_with(flagged + "  jnl L0 by f3\n" + leaves) && covered.find("set") == std::string::npos && covered.find("truth") == std::string::npos);
            const std::string kept = textOf(branching, Demanded, true, 1, 0, 1);
            BJIT_CHECK(kept.ends_with(flagged + "  jnl L0 by f3\n" + restored(4)) && kept.find("set") == std::string::npos);
            BJIT_CHECK(textOf(moving, Demanded, true, 1, 0, 1).ends_with("  jnl L0 by f3\n" + restored(5)));
            // Nor has a complement between them.
            BJIT_CHECK(textOf(complementing, Demanded, true, 1, 0, 1).ends_with(flagged + "  jl L0 by f3\n" + restored(4)));
            // With the flags plain, Settle makes the value the read wants, where the
            // flags are left.
            BJIT_CHECK(textOf(branching, Demanded, false, 0, 1, 2).ends_with(flagged + "  mov.32 v5, 0x0\n  setnl.8 v5\n  test.32 v5, v5\n  jne L0\n" + restored(4)));
            // What reads the value from a register has it made: a bit moved to a home.
            const std::string stored = textOf(storing, Demanded, true, 0, 1, 2);
            BJIT_CHECK(stored.find(compared) != std::string::npos && stored.ends_with("  test.32 v4, v4\n  je L0\n" + restored(12)));
        });

        const TestCase s_SchedulesConditions("Schedule has a comparison only a branch reads go right before the branch, past what writes the flags between them", []
        {
            const Host& host = amd64::host(false);
            // An exclusive or to EBX between the comparison and the branch: its xor writes
            // the flags.
            const bil::Block block = conditionBlock(bil::Opcode::LessSigned, ConditionBetweenTable[3], ConditionReadTable[0]);
            const auto prepared = bil::Interpreter::prepare(block);
            BJIT_CHECK(bil::verify(block) && prepared);
            if (!prepared)
            {
                return;
            }
            const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
            const std::string leaves = linkedExit(0x12000, leaving(0)) + "L0:\n" + linkedExit(0x11002, leaving(0));
            // What the block is scheduled, and what Settle tells the log of it, lowered
            // with optimizations.
            const auto loweredWith = [&](LoweringOptimizations optimizations) -> std::pair<std::string, std::string>
            {
                Log log;
                std::string settled;
                log.set([&](LogCategory, std::string_view line)
                {
                    if (line.starts_with("settle"))
                    {
                        settled = line;
                    }
                }, static_cast<LogCategories>(LogCategory::Lowering));
                const auto lowered = lower::lower(source, {}, amd64::forms(), optimizations, log, LoweringCheck::EveryStage, true);
                BJIT_CHECK(lowered && lowered->Stages.size() == 6 && verify(lowered->Code, host, BlockStage::Stacked));
                return { lowered && lowered->Stages.size() == 6 ? lowered->Stages[1].Text : std::string(), settled };
            };
            const auto text = [](const std::string& staged)
            {
                // Without the operations the dump names after each instruction.
                std::string plain;
                for (std::size_t at = 0; at < staged.size();)
                {
                    const std::size_t end = staged.find('\n', at);
                    const std::string_view line = std::string_view(staged).substr(at, end - at);
                    const std::size_t note = line.find("    ; ");
                    plain += line.substr(0, note);
                    plain += '\n';
                    at = end + 1;
                }
                return plain;
            };
            const auto [scheduled, kept] = loweredWith(PlainBoundary);
            BJIT_CHECK(text(scheduled).ends_with("  f3 = cmp.32 v1, v2\n  jnl L0 by f3\n" + leaves));
            if ((builtLogCategories() & static_cast<LogCategories>(LogCategory::Lowering)) != 0)
            {
                BJIT_CHECK(kept == "settle 0x00011000: 1 reads kept, 0 tested, 1 values made");
            }
            // In bIL's order the xor is between them, and the branch reads a value made
            // where the comparison is.
            const auto [unscheduled, tested] = loweredWith(PlainBoundary & ~static_cast<LoweringOptimizations>(LoweringOptimization::Schedule));
            BJIT_CHECK(text(unscheduled).find("  f3 = cmp.32 v1, v2\n  mov.32 v4, ") != std::string::npos && text(unscheduled).ends_with("  jnl L0 by f3\n" + leaves));
            if ((builtLogCategories() & static_cast<LogCategories>(LogCategory::Lowering)) != 0)
            {
                BJIT_CHECK(tested == "settle 0x00011000: 0 reads kept, 1 tested, 2 values made");
            }
        });

        const TestCase s_ConditionFormsAgree("amd64's forms that read a condition from the host's flags leave what the interpreter leaves, whatever is between the condition and its read", []
        {
            BothWays both;
            // EAX and ECX equal, either the less, and either the less only signed.
            constexpr std::array<std::array<std::uint32_t, 2>, 6> ComparedTable = { { { 5, 5 }, { 5, 6 }, { 6, 5 }, { 0x80000000, 1 }, { 1, 0x80000000 }, { 0xFFFFFFFF, 0 } } };
            std::uint32_t failures = 0;
            std::uint32_t cases = 0;
            for (const bil::Opcode code : ConditionTable)
            {
                for (const ConditionUse between : ConditionBetweenTable)
                {
                    for (const ConditionUse reads : ConditionReadTable)
                    {
                        const bil::Block block = conditionBlock(code, between, reads);
                        BJIT_CHECK(bil::verify(block));
                        for (const auto& compared : ComparedTable)
                        {
                            for (const std::uint32_t carry : { 0u, 1u })
                            {
                                ThreadContext start = startingState();
                                start.GPR[lift::slots::EAX] = compared[0];
                                start.GPR[lift::slots::ECX] = compared[1];
                                start.GPR[lift::slots::ESI] = 0x11111111;
                                start.GPR[lift::slots::EDI] = 0x22222222;
                                start.EFLAGS |= carry;
                                cases++;
                                failures += both.agree(block, start, amd64::forms(), AllFormed) ? 0 : 1;
                            }
                        }
                    }
                }
            }
            BJIT_CHECK(failures == 0 && cases == 10 * 4 * 8 * 6 * 2);
        });

        // A block of one operation, which ends it: what ends makes.
        using BlockEnd = void (*)(bil::Builder&);

        bil::Block endingBlock(BlockEnd ends)
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            ends(b);
            return block;
        }

        // The ways a block leaves for an address it computed, ESI's, and by a call.
        constexpr std::array<BlockEnd, 4> ComputedEndTable = {
            [](bil::Builder& b)
        {
            b.indirect(b.getState(lift::slots::ESI));
        },
            [](bil::Builder& b)
        {
            b.callIndirect(b.getState(lift::slots::ESI), 0x11002);
        },
            [](bil::Builder& b)
        {
            b.returnTo(b.getState(lift::slots::ESI));
        },
            [](bil::Builder& b)
        {
            b.call(0x12000, 0x11005);
        }
        };

        const TestCase s_CoversComputedExits("An indirect branch's form, an indirect call's and a return's copy the address to the host's register for it, then leave by the table, or by the host's call and return; a call's is a linked exit, or the host's call", []
        {
            const Host& host = amd64::host(false);
            const std::uint16_t mov = amd64::codeOf(amd64::Code::Mov);
            // The exit finds its address where a copy left it, and nothing but copies after.
            const auto violationWith = [&](const std::function<void(Builder&, std::uint32_t)>& before, ExitCondition condition)
            {
                return violationOf([&](Block&, Builder& builder)
                {
                    const std::uint32_t address = builder.add(bil::Type::I32);
                    builder.call(Handled, address, {}, NoOperation);
                    before(builder, address);
                    builder.exit(ExitCode::Indirect, condition);
                    if (condition != ExitCondition::Always)
                    {
                        builder.exit(ExitCode::Stopped, ExitCondition::Always);
                    }
                });
            };
            constexpr std::string_view None = "an exit to a computed address finds none: no copy before it left one in the host's register for it";
            const auto copies = [&](Builder& builder, std::uint32_t address)
            {
                builder.copy(hostOperand(host.ExitTarget, Access::Write), virtualOperand(address, Access::Read));
            };
            BJIT_CHECK(violationWith(copies, ExitCondition::Always).empty());
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t address)
            {
                copies(builder, address);
                builder.copy(hostOperand(EAX, Access::Write), contextField(0, 4));
            }, ExitCondition::Always)
                           .empty());
            BJIT_CHECK(violationWith([](Builder&, std::uint32_t)
            {
            }, ExitCondition::Always) == None);
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t address)
            {
                copies(builder, address);
                builder.marker({ .Hooked = true });
            }, ExitCondition::Always) == None);
            // The value written after its copy: the host's register keeps the copy, which
            // only an instruction that writes that register changes.
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t address)
            {
                copies(builder, address);
                builder.host(mov, 32, { virtualOperand(address, Access::Write), immediateOperand(4) });
            }, ExitCondition::Always)
                           .empty());
            BJIT_CHECK(violationWith([&](Builder& builder, std::uint32_t address)
            {
                copies(builder, address);
                builder.call(Handled, std::nullopt, {}, NoOperation);
            }, ExitCondition::Ended) == "an exit to a computed address is not always taken");

            std::uint32_t covers = 0;
            for (const BlockEnd ends : ComputedEndTable)
            {
                const bil::Block block = endingBlock(ends);
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    continue;
                }
                const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
                const auto covered = cover(source, {}, boundary(host), amd64::forms());
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0 && covered->Code.Calls.empty());
                if (!covered)
                {
                    continue;
                }
                const std::string text = print(covered->Code, host);
                const bool computed = block.Operations.back().Code != bil::Opcode::Call;
                BJIT_CHECK(text.ends_with(computed ? "  mov.32 v1, [r15+0x18]:4\n" + indirectExit(1, "", 0) : linkedExit(0x12000, leaving(0))));
                // Placed, the address goes from its slot to the register, with no
                // temporary between.
                Log log;
                const auto lowered = lower::lower(source, {}, amd64::forms(), PlainPlaced, log, LoweringCheck::EveryStage, false);
                BJIT_CHECK(lowered && verify(lowered->Code, host, BlockStage::Placed));
                // Exits by the host's call and return, which the plain boundary keeps.
                if (lowered && computed)
                {
                    const bil::Opcode code = block.Operations.back().Code;
                    const std::string exit = code == bil::Opcode::CallIndirect ? "  exit callindirect returning 0x00011002\n" : code == bil::Opcode::Return ? "  exit return\n"
                                                                                                                                                            : "  exit indirect\n";
                    BJIT_CHECK(print(lowered->Code, host).ends_with("  copy r14, s1\n" + homesLoaded() + leaving(0) + exit));
                }
                if (lowered && !computed)
                {
                    BJIT_CHECK(print(lowered->Code, host).ends_with(homesLoaded() + leaving(0) + "  exit call 0x00012000 returning 0x00011005\n"));
                }
                covers++;
            }
            BJIT_CHECK(covers == ComputedEndTable.size());
        });

        const TestCase s_ComputedExitFormsAgree("amd64's forms of calls, returns and indirect branches leave the block for where the interpreter does", []
        {
            BothWays both;
            // An address whose low half is another block's place in the table, and the last.
            constexpr std::array<Address, 3> TargetTable = { 0x00012340, 0x7FFE1000, 0xFFFFFFFC };
            for (const BlockEnd ends : ComputedEndTable)
            {
                const bil::Block block = endingBlock(ends);
                BJIT_CHECK(bil::verify(block));
                for (const Address target : TargetTable)
                {
                    ThreadContext start = startingState();
                    start.GPR[lift::slots::ESI] = target;
                    BJIT_CHECK(both.agree(block, start, amd64::forms(), AllFormed));
                    // The same block by the generic form alone is what both stand on.
                    BJIT_CHECK(both.agree(block, start, FormTable{}, static_cast<std::uint32_t>(block.Operations.size())));
                    const auto prepared = bil::Interpreter::prepare(block);
                    BJIT_CHECK(prepared);
                    if (prepared)
                    {
                        bil::Interpreter interpreter;
                        ThreadContext context = start;
                        const bil::BlockExit exit = interpreter.run(*prepared, &context);
                        BJIT_CHECK(exit.Target == (block.Operations.back().Code == bil::Opcode::Call ? 0x12000 : target));
                    }
                }
            }
        });

        // edx = 1, a fault where ZF is set, then edx = 2 and a jump.
        bil::Block faultingBlock()
        {
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
            bil::Builder b(block);
            b.setSource(0x11000);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 1));
            b.setSource(0x11002);
            b.faultIf(flagOf(b, bil::Flag::ZF), FaultKind::Arithmetic);
            b.setState(lift::slots::EDX, b.constant(bil::Type::I32, 2));
            b.jump(0x12000);
            return block;
        }

        // The ways a block leaves through the dispatcher with nothing to link.
        constexpr std::array<BlockEnd, 2> DispatchedEndTable = {
            [](bil::Builder& b)
        {
            b.exit(0x12000);
        },
            [](bil::Builder& b)
        {
            b.stop(StopReason::UnsupportedInstruction);
        }
        };

        const TestCase s_CoversStops("An exit's form leaves through the dispatcher for its target, and a stop's and a faultif's with the stop the thread's", []
        {
            const Host& host = amd64::host(false);
            // The exits are always taken, and a stop's record is the block's.
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            }).empty());
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.stop({ .Reason = StopReason::Fault, .Fault = FaultKind::Arithmetic, .Source = 0x11000 });
            }).empty());
            BJIT_CHECK(violationOf([](Block& block, Builder& builder)
            {
                builder.stop({ .Reason = StopReason::Fault, .Fault = FaultKind::Arithmetic, .Source = 0x11000 });
                block.Instructions.back().Detail = 7;
            }) == "stop 7 is not in the block");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.exit(ExitCode::Dispatched, ExitCondition::Ended, NoOperation, 0x12000);
                builder.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            }) == "an exit through the dispatcher is not always taken");
            BJIT_CHECK(violationOf([](Block& block, Builder& builder)
            {
                builder.call(Handled, std::nullopt, {}, NoOperation);
                builder.stop({ .Reason = StopReason::Fault, .Fault = FaultKind::Arithmetic, .Source = 0x11000 });
                block.Instructions.back().Condition = ExitCondition::Ended;
                builder.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            }) == "an exit that stops the thread is not always taken");

            // What cover makes of a block, and the stages after it.
            const auto textOf = [&](const bil::Block& block, bool lowered) -> std::string
            {
                const auto prepared = bil::Interpreter::prepare(block);
                BJIT_CHECK(bil::verify(block) && prepared);
                if (!prepared)
                {
                    return {};
                }
                const CoverSource source{ .Code = block, .Prepared = *prepared, .Target = host };
                if (lowered)
                {
                    Log log;
                    const auto all = lower::lower(source, {}, amd64::forms(), PlainBoundary, log, LoweringCheck::EveryStage, false);
                    BJIT_CHECK(all && verify(all->Code, host, BlockStage::Placed));
                    return all ? print(all->Code, host) : std::string();
                }
                const auto covered = cover(source, {}, boundary(host), amd64::forms());
                BJIT_CHECK(covered && verify(covered->Code, host) && covered->GenericForms == 0 && covered->Code.Calls.empty());
                return covered ? print(covered->Code, host) : std::string();
            };
            constexpr std::string_view Dispatched = "  exit dispatched 0x00012000\n";
            constexpr std::string_view Stopped = "  exit stop reason 2 fault 0 at 0x00011000\n";
            constexpr std::string_view Faulted = "  exit stop reason 1 fault 2 at 0x00011002\n";
            // They leave by the stubs' leave, with the host's control values, which
            // FloatControl loads before each.
            const std::string controls = std::format("  copy mxcsr, [r15{:+#x}]:4\n  copy fcw, [r15{:+#x}]:2\n", static_cast<std::int32_t>(offsetof(ThreadContext, HostMXCSR)), static_cast<std::int32_t>(offsetof(ThreadContext, HostFPUControl)));
            BJIT_CHECK(textOf(endingBlock(DispatchedEndTable[0]), false).ends_with(Dispatched));
            BJIT_CHECK(textOf(endingBlock(DispatchedEndTable[0]), true).ends_with(controls + std::string(Dispatched)));
            BJIT_CHECK(textOf(endingBlock(DispatchedEndTable[1]), false).ends_with(Stopped));
            BJIT_CHECK(textOf(endingBlock(DispatchedEndTable[1]), true).ends_with(controls + std::string(Stopped)));
            const std::string faulting = textOf(faultingBlock(), false);
            // The fault reads ZF of the flags the block entered with, and stores them.
            BJIT_CHECK(faulting.find("  jne L0 by f0\n" + statusStored(2, 0) + std::string(Faulted) + "L0:\n  mov.32 v") != std::string::npos);
            BJIT_CHECK(faulting.ends_with(linkedExit(0x12000, leaving(0))));
            const std::string lowered = textOf(faultingBlock(), true);
            BJIT_CHECK(lowered.find("  jne L0 by f0\n") != std::string::npos && lowered.find(controls + std::string(Faulted) + "L0:\n") != std::string::npos);
        });

        const TestCase s_StopFormsAgree("amd64's exit, stop and faultif forms leave the block as the interpreter does, the stop the thread's", []
        {
            BothWays both;
            const ThreadContext clear = startingState();
            ThreadContext set = clear;
            set.EFLAGS |= 0x40;
            for (const BlockEnd ends : DispatchedEndTable)
            {
                const bil::Block block = endingBlock(ends);
                BJIT_CHECK(bil::verify(block));
                BJIT_CHECK(both.agree(block, clear, amd64::forms(), AllFormed));
                // The same block by the generic form alone is what both stand on.
                BJIT_CHECK(both.agree(block, clear, FormTable{}, static_cast<std::uint32_t>(block.Operations.size())));
            }
            const bil::Block faulting = faultingBlock();
            BJIT_CHECK(bil::verify(faulting));
            for (const ThreadContext& start : { clear, set })
            {
                BJIT_CHECK(both.agree(faulting, start, amd64::forms(), AllFormed));
                BJIT_CHECK(both.agree(faulting, start, FormTable{}, static_cast<std::uint32_t>(faulting.Operations.size())));
            }
            // What the lowered code agreed with: the fault stops the thread at its
            // instruction, with what the block had done by then.
            const auto prepared = bil::Interpreter::prepare(faulting);
            BJIT_CHECK(prepared);
            if (prepared)
            {
                bil::Interpreter interpreter;
                ThreadContext context = set;
                const bil::BlockExit exit = interpreter.run(*prepared, &context);
                BJIT_CHECK(exit.Kind == bil::ExitKind::Stop && exit.Reason == StopReason::Fault && exit.Fault == FaultKind::Arithmetic && exit.Source == 0x11002);
                BJIT_CHECK(context.GPR[lift::slots::EDX] == 1);
            }
        });

        const TestCase s_Records("An exit as recorded leaves the dispatcher where the guest goes on, or why it stops", []
        {
            ThreadContext context{};
            const bil::BlockExit jump{ .Kind = bil::ExitKind::Jump, .Target = 0x12000 };
            leaveAsRecorded(&context, &jump);
            BJIT_CHECK(context.EIP == 0x12000 && context.Stop == StopReason::None);
            context.FaultAddress = 0x1234;
            const bil::BlockExit fault{ .Kind = bil::ExitKind::Stop, .Target = 0x12000, .Next = 0, .Reason = StopReason::Fault, .Fault = FaultKind::Arithmetic, .Source = 0x11003 };
            leaveAsRecorded(&context, &fault);
            BJIT_CHECK(context.EIP == 0x11003 && context.Stop == StopReason::Fault && context.Fault == FaultKind::Arithmetic && context.FaultAddress == 0);
        });

        const TestCase s_FlagsExpand("Each flags kind's expansion leaves the flags its definition defines, and the others clear, at every width", []
        {
            // As the interpreter has them where the lowering expands every operation.
            bil::setUnspecifiedFlags(bil::UnspecifiedFlags::Clear);
            namespace slots = lift::slots;
            std::mt19937 random(0xF1A6);
            constexpr std::array<bil::Type, 3> Widths = { bil::Type::I8, bil::Type::I16, bil::Type::I32 };
            constexpr std::array<std::uint32_t, 8> Edges = { 0, 1, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFFFFFF };
            const auto operand = [&]
            {
                return (random() & 3) == 0 ? Edges[random() % Edges.size()] : static_cast<std::uint32_t>(random());
            };
            for (std::size_t kindNumber = 0; kindNumber < bil::FlagsKindCount; kindNumber++)
            {
                const auto kind = static_cast<bil::FlagsKind>(kindNumber);
                // Of floats, not of these widths: COMISS's and UCOMISS's, which
                // FloatingPointTest checks in every mode, expanded too.
                if (kind == bil::FlagsKind::FloatCompare)
                {
                    continue;
                }
                const bil::FlagsDefinition& definition = bil::definitionOf(kind);
                for (const bil::Type width : Widths)
                {
                    bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x1000 };
                    bil::Builder b(block);
                    b.setSource(0x1000);
                    const auto data = [&](std::uint32_t slot)
                    {
                        const bil::Value value = b.getState(slot);
                        return width == bil::Type::I32 ? value : b.convert(bil::Opcode::Truncate, width, value);
                    };
                    const bil::Value a = data(slots::EAX);
                    const bil::Value count = data(slots::ECX);
                    const bil::Value before = b.getState(slots::Status);
                    const bil::Value flags = definition.DataOperands > 1 ? (definition.TakesFlags ? b.flagsOf(kind, { a, count }, before) : b.flagsOf(kind, { a, count })) : (definition.TakesFlags ? b.flagsOf(kind, { a }, before) : b.flagsOf(kind, { a }));
                    b.setState(slots::Status, flags);
                    b.jump(0x2000);
                    const std::optional<bil::Block> expanded = expand(block, amd64::host(false), LoweringExpansion::All);
                    BJIT_CHECK(expanded);
                    if (!expanded)
                    {
                        continue;
                    }
                    auto reference = bil::Interpreter::prepare(block);
                    auto expansion = bil::Interpreter::prepare(*expanded);
                    BJIT_CHECK(reference && expansion);
                    if (!reference || !expansion)
                    {
                        std::println(stderr, "{}", expansion ? std::string() : expansion.error().Message);
                        continue;
                    }
                    bil::Interpreter interpreter;
                    int reported = 0;
                    for (int run = 0; run < 2000; run++)
                    {
                        ThreadContext defined{};
                        defined.GPR[0] = operand();
                        defined.GPR[1] = kindNumber >= static_cast<std::size_t>(bil::FlagsKind::ShiftLeft) && kindNumber <= static_cast<std::size_t>(bil::FlagsKind::RotateRight) ? static_cast<std::uint32_t>(random() % 40) : operand();
                        defined.EFLAGS = 0x2 | (static_cast<std::uint32_t>(random()) & bil::StatusMask);
                        ThreadContext computed = defined;
                        interpreter.run(*reference, &defined);
                        interpreter.run(*expansion, &computed);
                        const std::uint32_t differing = (defined.EFLAGS ^ computed.EFLAGS) & bil::StatusMask;
                        BJIT_CHECK(differing == 0);
                        if (differing != 0 && reported++ < 3)
                        {
                            std::println(stderr, "flagsof.{}.{} a {:#x} b {:#x}: defined {:#x} expanded {:#x}, differing {:#x}", definition.Name, bil::typeName(width), computed.GPR[0], computed.GPR[1], defined.EFLAGS, computed.EFLAGS, differing);
                        }
                    }
                }
            }
            bil::setUnspecifiedFlags(bil::UnspecifiedFlags::Host);
        });
    }
}
