#include "Check.hpp"

#include "bil/Builder.hpp"
#include "bil/Interpreter.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lower/Block.hpp"
#include "lower/Boundary.hpp"
#include "lower/Builder.hpp"
#include "lower/Cover.hpp"
#include "lower/FloatControl.hpp"
#include "lower/Lowering.hpp"
#include "lower/Placement.hpp"
#include "lower/Printer.hpp"
#include "lower/RecordedExit.hpp"
#include "lower/Verifier.hpp"
#include "lower/amd64/Host.hpp"
#include "support/Log.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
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
            return memoryOperand({ .Base = amd64::Context, .Displacement = static_cast<std::int32_t>(offset), .Size = size }, Access::Read);
        }

        // What verify finds wrong with the block that build makes, or nothing.
        std::string violationOf(const std::function<void(Block&, Builder&)>& build)
        {
            Block block;
            Builder builder(block);
            build(block, builder);
            const auto verified = verify(block);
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
                return { .Code = Code, .Prepared = Prepared, .Target = amd64::host() };
            }
        };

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
            BJIT_CHECK(verify(block));
            constexpr std::string_view expected =
                "; 0x00011000 hooked\n"
                "  copy [r15+0x0]:4, rax\n"
                "  v0 = call\n"
                "  exit recorded if ended\n"
                "  v1 = call v0, v0\n"
                "  call v1\n"
                "  exit recorded\n";
            BJIT_CHECK(print(block, amd64::host()) == expected);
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
            const Host& host = amd64::host();
            const auto covered = cover(sample.source(), sample.Markers, boundary(host), {});
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            const Block& code = covered->Code;
            BJIT_CHECK(verify(code));
            BJIT_CHECK(covered->GenericForms == 5);
            BJIT_CHECK(code.Calls.size() == 5 && countOf(code, InstructionKind::Call) == 5);
            // A register each for the slot read, the constant and the sum.
            BJIT_CHECK(code.Registers.size() == 3);
            // Each call hands its operation to the handler the interpreter prepared for it.
            for (std::size_t i = 0; i < code.Calls.size(); i++)
            {
                BJIT_CHECK(code.Calls[i].Run == sample.Prepared.Instructions[i].Run && code.Calls[i].Source == sample.Code.Operations[i].Source);
            }
            // The homes stored at entry, flags first; loaded before the watched instruction,
            // flags last; and stored again after it.
            const std::size_t homes = host.Homes.size();
            BJIT_CHECK(code.Instructions.size() > homes && std::all_of(code.Instructions.begin(), code.Instructions.begin() + static_cast<std::ptrdiff_t>(homes), isStore));
            BJIT_CHECK(code.Instructions[0].Operands[1].Host == amd64::Flags);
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
            BJIT_CHECK((watched - 1)->Operands[0].Host == amd64::Flags);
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
            const auto covered = cover(sample.source(), sample.Markers, boundary(amd64::host()), std::span(&Constant, 1));
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code));
            BJIT_CHECK(covered->GenericForms == 4);
            BJIT_CHECK(std::ranges::count(covered->Code.Calls, &handle, &GenericCall::Run) == 1);
            // A block whose operations were not all prepared is not covered.
            bil::PreparedBlock fewer = sample.Prepared;
            fewer.Instructions.pop_back();
            const auto failed = cover({ .Code = sample.Code, .Prepared = fewer, .Target = amd64::host() }, sample.Markers, boundary(amd64::host()), {});
            BJIT_CHECK(!failed && failed.error().Stage == "cover");
        });

        const TestCase s_WritesControls("FloatControl loads the host's control values before each call and the last exit", []
        {
            const Sample sample;
            const Host& host = amd64::host();
            auto covered = cover(sample.source(), sample.Markers, boundary(host), {});
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            Block& code = covered->Code;
            const std::size_t before = code.Instructions.size();
            writeControls(code, host);
            BJIT_CHECK(verify(code));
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
            const auto lowered = lower::lower(sample.source(), sample.Markers, {}, log, true);
            BJIT_CHECK(lowered);
            if (!lowered)
            {
                return;
            }
            BJIT_CHECK(verify(lowered->Code));
            BJIT_CHECK(lowered->GenericForms == 5);
            // Every virtual register in a spill slot of its own.
            BJIT_CHECK(lowered->Places.SlotCount == 3 && lowered->Places.Slot == std::vector<std::uint32_t>({ 0, 1, 2 }));
            BJIT_CHECK(lowered->Stages.size() == 2 && lowered->Stages[0].Stage == "cover" && lowered->Stages[1].Stage == "floatcontrol");
            // The texts name each instruction's operation after it.
            BJIT_CHECK(lowered->Stages.size() == 2 && lowered->Stages[0].Text.find("v2 = call v0, v1    ; %2 = add.i32 %0, %1") != std::string::npos);
            if (logBuilt())
            {
                const std::vector<std::string> expected = {
                    "cover 0x00011000: 5 operations, 5 generic, 69 instructions",
                    "floatcontrol 0x00011000: 12 control writes",
                    "placement 0x00011000: 3 registers, 3 slots"
                };
                BJIT_CHECK(lines == expected);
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
    }
}
