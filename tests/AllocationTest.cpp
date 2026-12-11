#include "Check.hpp"

#include "lower/Allocation.hpp"
#include "lower/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Liveness.hpp"
#include "lower/Printer.hpp"
#include "lower/Verifier.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace bjit::tests
{
    namespace
    {
        using namespace lower;

        constexpr std::uint16_t Mov = amd64::codeOf(amd64::Code::Mov);
        constexpr std::uint16_t Add = amd64::codeOf(amd64::Code::Add);
        constexpr std::uint16_t Test = amd64::codeOf(amd64::Code::Test);
        constexpr std::uint16_t Jump = amd64::codeOf(amd64::Code::JumpIf);
        constexpr std::uint8_t Equal = amd64::conditionOf(amd64::Condition::Equal);

        // EAX's home, which a call of the host's functions changes by either platform's
        // convention, and EBX's, which none does.
        constexpr HostRegister Changed{ RegisterClass::General, 0 };
        constexpr HostRegister Kept{ RegisterClass::General, 3 };

        const bil::Instruction* handle(const bil::Instruction* instruction, bil::Frame&)
        {
            return instruction + 1;
        }

        Operand field(std::int32_t offset)
        {
            return memoryOperand(hostMemory(amd64::Context, offset, 4), Access::Write);
        }

        // The block as allocated, which must hold placed, and how many slots it has. With
        // no home borrowed, no constant made again and no copy narrowed, which these cases
        // are not of: those of the others they are.
        struct Allocated
        {
            std::string Text;
            std::uint32_t SlotCount = 0;
        };

        Allocated allocated(const std::function<void(Builder&)>& build, bool targeted = true, bool kept = true, bool based = false)
        {
            const Host& host = amd64::host(based);
            Block block;
            Builder builder(block);
            build(builder);
            BJIT_CHECK(verify(block, host, BlockStage::Settled));
            const auto placed = allocate(block, host, liveness(block, host), { .Targeted = targeted, .Kept = kept, .Borrowed = false, .Remade = false, .Narrowed = false });
            BJIT_CHECK(placed && verify(placed->Code, host, BlockStage::Placed));
            return placed ? Allocated{ print(placed->Code, host), placed->SlotCount } : Allocated{};
        }

        const TestCase s_KeepsRegisters("Allocation keeps a block's values in the host's temporaries from one instruction to the next, with no slot", []
        {
            const Allocated block = allocated([](Builder& b)
            {
                const std::uint32_t sum = b.add(bil::Type::I32);
                const std::uint32_t added = b.add(bil::Type::I32);
                b.host(Mov, 32, { virtualOperand(sum, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { virtualOperand(added, Access::Write), immediateOperand(6) });
                b.host(Add, 32, { virtualOperand(sum, Access::ReadWrite), virtualOperand(added, Access::Read) });
                b.copy(field(0x10), virtualOperand(sum, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(block.SlotCount == 0);
            BJIT_CHECK(block.Text == "  mov.32 r8, 0x5\n"
                                     "  mov.32 r11, 0x6\n"
                                     "  add.32 r8, r11\n"
                                     "  copy [r15+0x10]:4, r8\n"
                                     "  exit dispatched 0x00012000\n");
        });

        const TestCase s_GivesRegistersUp("Allocation with no temporary free has the value read again last give its up, stored once, and loads it where it is read", []
        {
            const Allocated block = allocated([](Builder& b)
            {
                std::uint32_t value[5]{};
                for (std::uint32_t i = 0; i < 5; i++)
                {
                    value[i] = b.add(bil::Type::I32);
                    b.host(Mov, 32, { virtualOperand(value[i], Access::Write), immediateOperand(i) });
                }
                for (std::uint32_t i = 1; i < 5; i++)
                {
                    b.host(Add, 32, { virtualOperand(value[0], Access::ReadWrite), virtualOperand(value[i], Access::Read) });
                }
                b.copy(field(0x10), virtualOperand(value[0], Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            // The sum is read last of the four, and the fifth value then: each gives its
            // temporary up to the other. A value read for the last time frees its own.
            BJIT_CHECK(block.SlotCount == 2);
            BJIT_CHECK(block.Text == "  mov.32 r8, 0x0\n"
                                     "  mov.32 r11, 0x1\n"
                                     "  mov.32 r12, 0x2\n"
                                     "  mov.32 r13, 0x3\n"
                                     "  copy s0, r8\n"
                                     "  mov.32 r8, 0x4\n"
                                     "  copy s1, r8\n"
                                     "  copy r8, s0\n"
                                     "  add.32 r8, r11\n"
                                     "  add.32 r8, r12\n"
                                     "  add.32 r8, r13\n"
                                     "  copy r11, s1\n"
                                     "  add.32 r8, r11\n"
                                     "  copy [r15+0x10]:4, r8\n"
                                     "  exit dispatched 0x00012000\n");
        });

        const TestCase s_ReadsHomes("Allocation has a value copied from a home be the home until the home is written, and ESP's home copied where it holds a pointer", []
        {
            // Read in the home, and written back to it: made in the home, the old value
            // copied aside first.
            const Allocated read = allocated([](Builder& b)
            {
                const std::uint32_t old = b.add(bil::Type::I32);
                const std::uint32_t made = b.add(bil::Type::I32);
                b.copy(virtualOperand(old, Access::Write), hostOperand(Changed, Access::Read));
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(7) });
                b.host(Add, 32, { virtualOperand(made, Access::ReadWrite), virtualOperand(old, Access::Read) });
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(made, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(read.SlotCount == 0);
            BJIT_CHECK(read.Text == "  copy r8, rax\n"
                                    "  mov.32 rax, 0x7\n"
                                    "  add.32 rax, r8\n"
                                    "  exit linked 0x00012000\n");

            // Still read once the home is written: in a temporary from the write. And a
            // copy back to the home it is makes nothing.
            const Allocated kept = allocated([](Builder& b)
            {
                const std::uint32_t old = b.add(bil::Type::I32);
                const std::uint32_t made = b.add(bil::Type::I32);
                b.copy(virtualOperand(old, Access::Write), hostOperand(Changed, Access::Read));
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(old, Access::Read));
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(7) });
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(made, Access::Read));
                b.host(Add, 32, { virtualOperand(made, Access::ReadWrite), virtualOperand(old, Access::Read) });
                b.copy(hostOperand(Kept, Access::Write), virtualOperand(made, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            }, false);
            BJIT_CHECK(kept.SlotCount == 0);
            BJIT_CHECK(kept.Text == "  mov.32 r8, 0x7\n"
                                    "  copy r11, rax\n"
                                    "  copy rax, r8\n"
                                    "  add.32 r8, r11\n"
                                    "  copy rbx, r8\n"
                                    "  exit linked 0x00012000\n");

            // Read and written by one instruction, and ending elsewhere: in a temporary
            // of its own.
            const Allocated changed = allocated([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                b.copy(virtualOperand(value, Access::Write), hostOperand(Changed, Access::Read));
                b.host(Add, 32, { virtualOperand(value, Access::ReadWrite), immediateOperand(4) });
                b.copy(field(0x10), virtualOperand(value, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(changed.Text == "  copy r8, rax\n"
                                       "  add.32 r8, 0x4\n"
                                       "  copy [r15+0x10]:4, r8\n"
                                       "  exit linked 0x00012000\n");

            // With based addressing, ESP's home holds a pointer, which the copy makes the
            // value; without, the value itself.
            const auto pointer = [](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                b.copy(virtualOperand(value, Access::Write), hostOperand(amd64::StackPointer, Access::Read));
                b.copy(field(0x10), virtualOperand(value, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            };
            BJIT_CHECK(allocated(pointer, true, true, true).Text == "  copy r8, r9\n"
                                                                    "  copy [r15+0x10]:4, r8\n"
                                                                    "  exit dispatched 0x00012000\n");
            BJIT_CHECK(allocated(pointer).Text == "  copy [r15+0x10]:4, r9\n"
                                                  "  exit dispatched 0x00012000\n");
        });

        const TestCase s_WritesHomes("Allocation writes a value in the home it ends in where the home is free until then, and in a temporary where it is not or that is switched off", []
        {
            const auto changes = [](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                b.copy(virtualOperand(value, Access::Write), hostOperand(Changed, Access::Read));
                b.host(Add, 32, { virtualOperand(value, Access::ReadWrite), immediateOperand(4) });
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(value, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            };
            // The guest's register changed in place.
            BJIT_CHECK(allocated(changes).Text == "  add.32 rax, 0x4\n"
                                                  "  exit linked 0x00012000\n");
            BJIT_CHECK(allocated(changes, false).Text == "  copy r8, rax\n"
                                                         "  add.32 r8, 0x4\n"
                                                         "  copy rax, r8\n"
                                                         "  exit linked 0x00012000\n");

            // Made for another home, from memory and by an instruction, with more than
            // one write: each in the home.
            const Allocated made = allocated([](Builder& b)
            {
                const std::uint32_t loaded = b.add(bil::Type::I32);
                const std::uint32_t sum = b.add(bil::Type::I32);
                b.copy(virtualOperand(loaded, Access::Write), memoryOperand(hostMemory(amd64::Context, 0x10, 4), Access::Read));
                b.host(Mov, 32, { virtualOperand(sum, Access::Write), immediateOperand(7) });
                b.host(Add, 32, { virtualOperand(sum, Access::ReadWrite), virtualOperand(loaded, Access::Read) });
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(loaded, Access::Read));
                b.copy(hostOperand(Kept, Access::Write), virtualOperand(sum, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(made.SlotCount == 0);
            BJIT_CHECK(made.Text == "  copy rax, [r15+0x10]:4\n"
                                    "  mov.32 rbx, 0x7\n"
                                    "  add.32 rbx, rax\n"
                                    "  exit linked 0x00012000\n");

            // The home's old value is read after the write: by a virtual register, copied
            // aside before the value is made in the home, and by a copy of guest state
            // from the home.
            const Allocated read = allocated([](Builder& b)
            {
                const std::uint32_t old = b.add(bil::Type::I32);
                const std::uint32_t made = b.add(bil::Type::I32);
                b.copy(virtualOperand(old, Access::Write), hostOperand(Changed, Access::Read));
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(7) });
                b.copy(field(0x10), virtualOperand(old, Access::Read));
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(made, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(read.Text == "  copy r8, rax\n"
                                    "  mov.32 rax, 0x7\n"
                                    "  copy [r15+0x10]:4, r8\n"
                                    "  exit linked 0x00012000\n");
            const Allocated left = allocated([](Builder& b)
            {
                const std::uint32_t made = b.add(bil::Type::I32);
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(7) });
                b.copy(field(0x10), hostOperand(Changed, Access::Read));
                b.copy(hostOperand(Changed, Access::Write), virtualOperand(made, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(left.Text == "  mov.32 r8, 0x7\n"
                                    "  copy [r15+0x10]:4, rax\n"
                                    "  copy rax, r8\n"
                                    "  exit linked 0x00012000\n");
        });

        const TestCase s_CallsFromSlots("Allocation has a call's operands in their slots, a value in a home the call keeps stay there, and one read after the call in a temporary the call keeps, or with that off, nothing in a temporary across it", []
        {
            const auto calls = [](Builder& b)
            {
                const std::uint32_t made = b.add(bil::Type::I32);
                const std::uint32_t changed = b.add(bil::Type::I32);
                const std::uint32_t kept = b.add(bil::Type::I32);
                const std::uint32_t result = b.add(bil::Type::I32);
                const std::uint32_t operands[2] = { made, changed };
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(5) });
                b.copy(virtualOperand(changed, Access::Write), hostOperand(Changed, Access::Read));
                b.copy(virtualOperand(kept, Access::Write), hostOperand(Kept, Access::Read));
                b.call({ .Run = &handle, .Immediate = 0, .Auxiliary = 0, .Source = 0x11000 }, result, operands, NoOperation);
                b.host(Add, 32, { virtualOperand(result, Access::ReadWrite), virtualOperand(kept, Access::Read) });
                b.host(Add, 32, { virtualOperand(result, Access::ReadWrite), virtualOperand(changed, Access::Read) });
                b.copy(field(0x10), virtualOperand(result, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            };
            // The home the call changes is read after it: in R12 across the call, and in
            // its slot for the call to read.
            const Allocated across = allocated(calls);
            BJIT_CHECK(across.SlotCount == 3);
            BJIT_CHECK(across.Text == "  mov.32 r8, 0x5\n"
                                      "  copy r12, rax\n"
                                      "  copy s0, r8\n"
                                      "  copy s1, r12\n"
                                      "  s2 = call s0, s1\n"
                                      "  copy r8, s2\n"
                                      "  add.32 r8, rbx\n"
                                      "  add.32 r8, r12\n"
                                      "  copy [r15+0x10]:4, r8\n"
                                      "  exit dispatched 0x00012000\n");

            // A value made before a call and read after it takes R12 from the start.
            const Allocated made = allocated([](Builder& b)
            {
                const std::uint32_t early = b.add(bil::Type::I32);
                const std::uint32_t operand = b.add(bil::Type::I32);
                const std::uint32_t result = b.add(bil::Type::I32);
                const std::uint32_t operands[1] = { operand };
                b.host(Mov, 32, { virtualOperand(early, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { virtualOperand(operand, Access::Write), immediateOperand(6) });
                b.call({ .Run = &handle, .Immediate = 0, .Auxiliary = 0, .Source = 0x11000 }, result, operands, NoOperation);
                b.host(Add, 32, { virtualOperand(result, Access::ReadWrite), virtualOperand(early, Access::Read) });
                b.copy(field(0x10), virtualOperand(result, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(made.SlotCount == 2);
            BJIT_CHECK(made.Text == "  mov.32 r12, 0x5\n"
                                    "  mov.32 r8, 0x6\n"
                                    "  copy s0, r8\n"
                                    "  s1 = call s0\n"
                                    "  copy r8, s1\n"
                                    "  add.32 r8, r12\n"
                                    "  copy [r15+0x10]:4, r8\n"
                                    "  exit dispatched 0x00012000\n");

            const Allocated block = allocated(calls, true, false);
            BJIT_CHECK(block.SlotCount == 3);
            BJIT_CHECK(block.Text == "  mov.32 r8, 0x5\n"
                                     "  copy s0, rax\n"
                                     "  copy s1, r8\n"
                                     "  s2 = call s1, s0\n"
                                     "  copy r8, s2\n"
                                     "  add.32 r8, rbx\n"
                                     "  copy r11, s0\n"
                                     "  add.32 r8, r11\n"
                                     "  copy [r15+0x10]:4, r8\n"
                                     "  exit dispatched 0x00012000\n");
        });

        const TestCase s_MeetsAtLabels("Allocation stores what is live at a label before what goes to it and what falls into it, and reads it from its slot after", []
        {
            const Allocated block = allocated([](Builder& b)
            {
                const std::uint32_t tested = b.add(bil::Type::I32);
                const std::uint32_t sum = b.add(bil::Type::I32);
                const std::uint32_t label = b.label();
                b.host(Mov, 32, { virtualOperand(tested, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { virtualOperand(sum, Access::Write), immediateOperand(6) });
                b.host(Test, 32, { virtualOperand(tested, Access::Read), virtualOperand(tested, Access::Read) });
                b.conditional(Jump, Equal, 0, { labelOperand(label) });
                b.host(Add, 32, { virtualOperand(sum, Access::ReadWrite), virtualOperand(tested, Access::Read) });
                b.bind(label);
                b.copy(field(0x10), virtualOperand(sum, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            // The value tested is not live at the label, and has no slot.
            BJIT_CHECK(block.SlotCount == 1);
            BJIT_CHECK(block.Text == "  mov.32 r8, 0x5\n"
                                     "  mov.32 r11, 0x6\n"
                                     "  test.32 r8, r8\n"
                                     "  copy s0, r11\n"
                                     "  je L0\n"
                                     "  add.32 r11, r8\n"
                                     "  copy s0, r11\n"
                                     "L0:\n"
                                     "  copy r8, s0\n"
                                     "  copy [r15+0x10]:4, r8\n"
                                     "  exit dispatched 0x00012000\n");
        });

        const TestCase s_SpillsAtHooks("Allocation has nothing in a register of the host's across a hooked instruction, a home's value included", []
        {
            const Allocated block = allocated([](Builder& b)
            {
                const std::uint32_t old = b.add(bil::Type::I32);
                const std::uint32_t made = b.add(bil::Type::I32);
                b.copy(virtualOperand(old, Access::Write), hostOperand(Kept, Access::Read));
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(5) });
                b.marker({ .At = 0x11000, .Next = 0x11002, .Hooked = true, .Watched = false });
                b.host(Add, 32, { virtualOperand(made, Access::ReadWrite), virtualOperand(old, Access::Read) });
                b.copy(field(0x10), virtualOperand(made, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(block.SlotCount == 2);
            BJIT_CHECK(block.Text == "  mov.32 r8, 0x5\n"
                                     "  copy s0, r8\n"
                                     "  copy s1, rbx\n"
                                     "; 0x00011000 hooked\n"
                                     "  copy r8, s0\n"
                                     "  copy r11, s1\n"
                                     "  add.32 r8, r11\n"
                                     "  copy [r15+0x10]:4, r8\n"
                                     "  exit dispatched 0x00012000\n");
        });
    }
}
