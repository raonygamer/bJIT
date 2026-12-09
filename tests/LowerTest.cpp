#include "Check.hpp"

#include "bil/Builder.hpp"
#include "bil/Interpreter.hpp"
#include "execute/ExecutionStubTable.hpp"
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
#include "lower/amd64/Encoder.hpp"
#include "lower/amd64/Form.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"
#include "support/Log.hpp"

#include <asmjit/x86.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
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
            return memoryOperand({ .Base = amd64::Context, .Displacement = static_cast<std::int32_t>(offset), .Size = size }, Access::Read);
        }

        // What verify finds wrong with the block that build makes, or nothing.
        std::string violationOf(const std::function<void(Block&, Builder&)>& build)
        {
            Block block;
            Builder builder(block);
            build(block, builder);
            const auto verified = verify(block, amd64::host());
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
            BJIT_CHECK(verify(block, amd64::host()));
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
            BJIT_CHECK(verify(code, host));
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
            FormTable forms{};
            forms[static_cast<std::size_t>(bil::Opcode::Const)] = std::span(&Constant, 1);
            // A form is asked only of its opcode's operations.
            forms[static_cast<std::size_t>(bil::Opcode::Add)] = std::span(&Constant, 1);
            const auto covered = cover(sample.source(), sample.Markers, boundary(amd64::host()), forms);
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code, amd64::host()));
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
            const auto lowered = lower::lower(sample.source(), sample.Markers, {}, log, true);
            BJIT_CHECK(lowered);
            if (!lowered)
            {
                return;
            }
            BJIT_CHECK(verify(lowered->Code, amd64::host(), true));
            BJIT_CHECK(lowered->GenericForms == 5);
            // Every virtual register in a spill slot of its own.
            BJIT_CHECK(lowered->SlotCount == 3);
            BJIT_CHECK(lowered->Stages.size() == 3 && lowered->Stages[0].Stage == "cover" && lowered->Stages[1].Stage == "floatcontrol" && lowered->Stages[2].Stage == "placement");
            // The texts name each instruction's operation after it; a call's registers are
            // their slots once placed.
            BJIT_CHECK(lowered->Stages.size() == 3 && lowered->Stages[0].Text.find("v2 = call v0, v1    ; %2 = add.i32 %0, %1") != std::string::npos);
            BJIT_CHECK(lowered->Stages.size() == 3 && lowered->Stages[2].Text.find("s2 = call s0, s1    ; %2 = add.i32 %0, %1") != std::string::npos);
            if (logBuilt())
            {
                const std::vector<std::string> expected = {
                    "cover 0x00011000: 5 operations, 5 generic, 69 instructions",
                    "floatcontrol 0x00011000: 12 control writes",
                    "placement 0x00011000: 3 registers, 3 slots, 0 copies"
                };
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
                builder.host(mov, 8, { memoryOperand({ .Base = amd64::Context, .Displacement = 0, .Size = 1 }, Access::Write), virtualOperand(value, Access::Read) });
                ended(builder);
            }).empty());
            BJIT_CHECK(violationOf([&](Block&, Builder& builder)
            {
                builder.host(amd64::codeOf(amd64::Code::Count), 32, {});
                ended(builder);
            }) == "amd64 has no instruction 9");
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
            // Placed, a block has no virtual register left.
            Block block;
            Builder builder(block);
            const std::uint32_t value = builder.add(bil::Type::I32);
            builder.host(mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
            ended(builder);
            BJIT_CHECK(verify(block, amd64::host()));
            const auto placed = verify(block, amd64::host(), true);
            BJIT_CHECK(!placed && placed.error().Reason == "v0 has no place");
        });

        const TestCase s_CoversWithForms("Cover takes the operations amd64 has forms of by them, and the rest by the generic form", []
        {
            const Sample sample;
            const auto covered = cover(sample.source(), sample.Markers, boundary(amd64::host()), amd64::forms());
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            BJIT_CHECK(verify(covered->Code, amd64::host()));
            // Only the jump is left to its handler.
            BJIT_CHECK(covered->GenericForms == 1 && covered->Code.Calls.size() == 1);
            const std::string text = print(covered->Code, amd64::host());
            constexpr std::string_view expected =
                "  mov.32 v0, [r15+0x0]:4\n"
                "  mov.32 v1, 0x4\n"
                "  copy v2, v0\n"
                "  add.32 v2, v1\n"
                "  mov.32 [r15+0x0]:4, v2\n";
            BJIT_CHECK(text.find(expected) != std::string::npos);
        });

        const TestCase s_Places("Placement gives every virtual register a spill slot, and an instruction's operands the host's temporaries", []
        {
            const Sample sample;
            const auto covered = cover(sample.source(), {}, boundary(amd64::host()), amd64::forms());
            BJIT_CHECK(covered);
            if (!covered)
            {
                return;
            }
            const auto placed = place(covered->Code, amd64::host());
            BJIT_CHECK(placed);
            if (!placed)
            {
                return;
            }
            BJIT_CHECK(verify(placed->Code, amd64::host(), true));
            BJIT_CHECK(placed->SlotCount == 3);
            // Read operands loaded before their instruction and written ones stored after
            // it; a copy between two slots goes through a temporary.
            constexpr std::string_view expected =
                "  mov.32 rax, [r15+0x0]:4\n"
                "  copy s0, rax\n"
                "  mov.32 rax, 0x4\n"
                "  copy s1, rax\n"
                "  copy rax, s0\n"
                "  copy s2, rax\n"
                "  copy rax, s2\n"
                "  copy rcx, s1\n"
                "  add.32 rax, rcx\n"
                "  copy s2, rax\n"
                "  copy rax, s2\n"
                "  mov.32 [r15+0x0]:4, rax\n"
                "  call\n"
                "  exit recorded\n";
            const std::string text = print(placed->Code, amd64::host());
            BJIT_CHECK(text.ends_with(expected));
            // A host without temporaries places no instruction of its own.
            Host bare = amd64::host();
            bare.Temporaries = {};
            const auto failed = place(covered->Code, bare);
            BJIT_CHECK(!failed && failed.error().Stage == "placement");
        });

        std::uint32_t neverRuns(ThreadContext*)
        {
            return 0;
        }

        // Runs bIL blocks both ways from one state: by the interpreter, and as amd64 code
        // lowered with forms, entered through execution stubs of its own. The blocks access
        // no guest memory, and so need no guest.
        class BothWays
        {
        public:
            BothWays()
            {
                auto stubs = ExecutionStubTable::create(m_Runtime, 0, &neverRuns, &neverRuns);
                BJIT_CHECK(stubs);
                if (stubs)
                {
                    m_Stubs.emplace(*stubs);
                }
            }

            // Whether code, from start, leaves every slot of guest state and EIP the same
            // both ways, with generic of its operations left to the generic form.
            bool agree(const bil::Block& code, const ThreadContext& start, const FormTable& forms, std::uint32_t generic)
            {
                const auto prepared = bil::Interpreter::prepare(code);
                if (!m_Stubs || !prepared)
                {
                    return false;
                }
                ThreadContext interpreted = start;
                const bil::BlockExit exit = m_Interpreter.run(*prepared, &interpreted);
                leaveAsRecorded(&interpreted, &exit);

                const Marker marker{ .At = code.Start, .Next = code.Start, .Hooked = false, .Watched = false };
                const auto lowering = lower::lower({ .Code = code, .Prepared = *prepared, .Target = amd64::host() }, std::span(&marker, 1), forms, m_Log, false);
                if (!lowering || lowering->GenericForms != generic)
                {
                    return false;
                }
                asmjit::CodeHolder holder;
                holder.init(m_Runtime.environment());
                asmjit::x86::Assembler assembler(&holder);
                const auto encoding = amd64::encode(assembler, *lowering, { .LeaveStub = m_Stubs->leaveAddress(), .HookStub = m_Stubs->hookAddress(), .Based = false });
                void* host = nullptr;
                if (!encoding || m_Runtime._add(&host, &holder) != asmjit::Error::kOk)
                {
                    return false;
                }
                ThreadContext lowered = start;
                lowered.Target = reinterpret_cast<std::uint64_t>(host);
                m_Stubs->enter(lowered);
                m_Runtime._release(host);
                return sameState(*code.Layout, interpreted, lowered);
            }

        private:
            static bool sameState(const bil::StateLayout& layout, const ThreadContext& left, const ThreadContext& right)
            {
                constexpr std::size_t ByteCountTable[bil::TypeCount] = { 1, 1, 2, 4, 8, 4, 8, 16, 10 };
                const auto* leftBytes = reinterpret_cast<const std::byte*>(&left);
                const auto* rightBytes = reinterpret_cast<const std::byte*>(&right);
                for (std::uint32_t number = 0; number < layout.size(); number++)
                {
                    const bil::Slot& slot = layout.slot(number);
                    if (std::memcmp(leftBytes + slot.Home.Offset, rightBytes + slot.Home.Offset, ByteCountTable[static_cast<std::size_t>(slot.DataType)]) != 0)
                    {
                        return false;
                    }
                }
                return left.EIP == right.EIP && left.Stop == right.Stop;
            }

            asmjit::JitRuntime m_Runtime;
            std::optional<ExecutionStubTable> m_Stubs;
            bil::Interpreter m_Interpreter;
            Log m_Log;
        };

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
        // above its type's: zero-extended by the interpreter's handler, which copies the
        // cell.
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
            b.setState(lift::slots::EDX, type == bil::Type::I32 ? value : b.convert(bil::Opcode::ZeroExtend, bil::Type::I32, value));
            b.setState(lift::slots::MM + 2, b.convert(bil::Opcode::ZeroExtend, bil::Type::I64, value));
        }

        const TestCase s_FormsAgree("amd64's integer forms leave what the interpreter leaves, of every type they take", []
        {
            BothWays both;
            const ThreadContext start = startingState();
            constexpr std::array<bil::Type, 4> IntegerTable = { bil::Type::I8, bil::Type::I16, bil::Type::I32, bil::Type::I64 };
            constexpr std::array<bil::Opcode, 5> BinaryTable = { bil::Opcode::Add, bil::Opcode::Sub, bil::Opcode::And, bil::Opcode::Or, bil::Opcode::Xor };
            constexpr std::array<bil::Opcode, 2> UnaryTable = { bil::Opcode::Neg, bil::Opcode::Not };
            // The zero extensions keep makes, and the jump.
            const auto genericOf = [](bil::Type type)
            {
                constexpr std::uint32_t CountTable[bil::TypeCount] = { 3, 3, 3, 2, 1, 0, 0, 0, 0 };
                return CountTable[static_cast<std::size_t>(type)];
            };
            std::uint32_t failures = 0;
            for (const bil::Type type : IntegerTable)
            {
                for (const std::uint64_t left : ValueTable)
                {
                    for (const bil::Opcode code : UnaryTable)
                    {
                        bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                        bil::Builder b(block);
                        b.setSource(0x11000);
                        keep(b, b.unary(code, b.constant(type, cut(left, type))), type);
                        b.jump(0x12000);
                        failures += both.agree(block, start, amd64::forms(), genericOf(type)) ? 0 : 1;
                    }
                    for (const std::uint64_t right : ValueTable)
                    {
                        for (const bil::Opcode code : BinaryTable)
                        {
                            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0x11000, .Operations = {} };
                            bil::Builder b(block);
                            b.setSource(0x11000);
                            keep(b, b.binary(code, b.constant(type, cut(left, type)), b.constant(type, cut(right, type))), type);
                            b.jump(0x12000);
                            failures += both.agree(block, start, amd64::forms(), genericOf(type)) ? 0 : 1;
                        }
                    }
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
            // An i1's bit is left to its handler, and what the forms make of i1s is not.
            const bil::Value carry = b.getState(lift::slots::CF);
            const bil::Value one = b.constant(bil::Type::I1, 1);
            b.setState(lift::slots::ZF, b.unary(bil::Opcode::Not, carry));
            b.setState(lift::slots::SF, b.binary(bil::Opcode::Xor, carry, one));
            b.setState(lift::slots::OF, b.binary(bil::Opcode::And, b.binary(bil::Opcode::Or, carry, one), one));
            b.jump(0x12000);
            // The two zero extensions, the flag read and the three flag writes, and the jump.
            BJIT_CHECK(both.agree(block, start, amd64::forms(), 7));
            ThreadContext carrying = start;
            carrying.EFLAGS |= 1;
            BJIT_CHECK(both.agree(block, carrying, amd64::forms(), 7));
            // The same block by the generic form alone is what both stand on.
            BJIT_CHECK(both.agree(block, start, FormTable{}, static_cast<std::uint32_t>(block.Operations.size())));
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
