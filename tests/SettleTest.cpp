#include "Check.hpp"

#include "lower/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Printer.hpp"
#include "lower/Settle.hpp"
#include "lower/Verifier.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace bjit::tests
{
    namespace
    {
        using namespace lower;

        constexpr std::uint16_t Mov = amd64::codeOf(amd64::Code::Mov);
        constexpr std::uint16_t Add = amd64::codeOf(amd64::Code::Add);
        constexpr std::uint16_t Compare = amd64::codeOf(amd64::Code::Compare);
        constexpr std::uint16_t Test = amd64::codeOf(amd64::Code::Test);
        constexpr std::uint16_t Set = amd64::codeOf(amd64::Code::Set);
        constexpr std::uint16_t Jump = amd64::codeOf(amd64::Code::JumpIf);
        constexpr std::uint8_t Equal = amd64::conditionOf(amd64::Condition::Equal);
        constexpr std::uint8_t NotEqual = amd64::conditionOf(amd64::Condition::NotEqual);
        constexpr std::uint8_t Below = amd64::conditionOf(amd64::Condition::Below);

        // What is between a comparison and the jump that reads it: given the builder, the
        // register compared and the comparison's flags register.
        using Between = std::function<void(Builder&, std::uint32_t, std::uint32_t)>;

        void nothing(Builder&, std::uint32_t, std::uint32_t)
        {
        }

        // v0 made 5 and compared with 4, which leaves f1; what between adds; a jump to L0
        // where f1 says not equal; a linked exit, and L0's.
        Block comparing(const Between& between)
        {
            Block block;
            Builder builder(block);
            const std::uint32_t value = builder.add(bil::Type::I32);
            const std::uint32_t flags = builder.flags();
            const std::uint32_t label = builder.label();
            builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
            builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
            between(builder, value, flags);
            builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, flags);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            builder.bind(label);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x13000);
            return block;
        }

        constexpr std::string_view Leaves =
            "  exit linked 0x00012000\n"
            "L0:\n"
            "  exit linked 0x00013000\n";

        // What Settle makes of the block, kept or plain: its text, where it holds settled
        // and has kept, tested and made as many; else what is wrong with it.
        std::string settledText(Block block, bool kept, std::uint32_t keeps, std::uint32_t tests, std::uint32_t makes)
        {
            const Host& host = amd64::host(false);
            if (const auto covered = verify(block, host); !covered)
            {
                return "covered: " + covered.error().Reason;
            }
            auto settled = settle(std::move(block), host, kept);
            if (!settled)
            {
                return "failed: " + settled.error().Reason;
            }
            if (const auto verified = verify(settled->Code, host, BlockStage::Settled); !verified)
            {
                return "settled: " + verified.error().Reason;
            }
            if (settled->Kept != keeps || settled->Tested != tests || settled->Made != makes)
            {
                return std::format("{} kept, {} tested, {} made", settled->Kept, settled->Tested, settled->Made);
            }
            return print(settled->Code, host);
        }

        const TestCase s_SettlesPlain("Settle's plain version reads every condition from a value, made where its flags register is left", []
        {
            const std::string expected =
                "  truth v2 = f1 ne\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v2, 0x0\n"
                "  setne.8 v2\n"
                "  test.32 v2, v2\n"
                "  jne L0\n" +
                std::string(Leaves);
            BJIT_CHECK(settledText(comparing(&nothing), false, 0, 1, 1) == expected);
            // A truth's register is the value: nothing is made.
            const auto told = [](Builder& builder, std::uint32_t, std::uint32_t flags)
            {
                const std::uint32_t value = builder.add(bil::Type::I1);
                builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                builder.conditional(Set, NotEqual, 8, { virtualOperand(value, Access::ReadWrite) });
                builder.truth(flags, NotEqual, value);
            };
            BJIT_CHECK(settledText(comparing(told), false, 0, 1, 0) == expected);
            // So is a truth of the opposite condition's, read where it is clear.
            const auto opposite = [](Builder& builder, std::uint32_t, std::uint32_t flags)
            {
                const std::uint32_t value = builder.add(bil::Type::I1);
                builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                builder.conditional(Set, Equal, 8, { virtualOperand(value, Access::ReadWrite) });
                builder.truth(flags, Equal, value);
            };
            const std::string cleared =
                "  truth v2 = f1 e\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v2, 0x0\n"
                "  sete.8 v2\n"
                "  test.32 v2, v2\n"
                "  je L0\n" +
                std::string(Leaves);
            BJIT_CHECK(settledText(comparing(opposite), false, 0, 1, 0) == cleared);
            // One of another condition is no value of this one.
            const auto other = [](Builder& builder, std::uint32_t, std::uint32_t flags)
            {
                const std::uint32_t value = builder.add(bil::Type::I1);
                builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(0) });
                builder.conditional(Set, Below, 8, { virtualOperand(value, Access::ReadWrite) });
                builder.truth(flags, Below, value);
            };
            const std::string both =
                "  truth v2 = f1 b\n"
                "  truth v3 = f1 ne\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v3, 0x0\n"
                "  setne.8 v3\n"
                "  mov.32 v2, 0x0\n"
                "  setb.8 v2\n"
                "  test.32 v3, v3\n"
                "  jne L0\n" +
                std::string(Leaves);
            BJIT_CHECK(settledText(comparing(other), false, 0, 1, 1) == both);
            // Two reads of one condition test one value.
            Block twice;
            Builder builder(twice);
            const std::uint32_t value = builder.add(bil::Type::I32);
            const std::uint32_t flags = builder.flags();
            const std::uint32_t first = builder.label();
            const std::uint32_t second = builder.label();
            builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
            builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
            builder.conditional(Jump, NotEqual, 0, { labelOperand(first) }, NoOperation, flags);
            builder.conditional(Jump, NotEqual, 0, { labelOperand(second) }, NoOperation, flags);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            builder.bind(first);
            builder.bind(second);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x13000);
            const std::string tested =
                "  truth v2 = f1 ne\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v2, 0x0\n"
                "  setne.8 v2\n"
                "  test.32 v2, v2\n"
                "  jne L0\n"
                "  test.32 v2, v2\n"
                "  jne L1\n"
                "  exit linked 0x00012000\n"
                "L0:\n"
                "L1:\n"
                "  exit linked 0x00013000\n";
            BJIT_CHECK(settledText(twice, false, 0, 2, 1) == tested);
            // Kept, both read the flags: a jump leaves them.
            BJIT_CHECK(settledText(twice, true, 2, 0, 0) == print(twice, amd64::host(false)));
            // A read of the opposite condition tests the same value, where it is clear.
            twice.Instructions[3].FlagCondition = Equal;
            const std::string eitherWay =
                "  truth v2 = f1 ne\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v2, 0x0\n"
                "  setne.8 v2\n"
                "  test.32 v2, v2\n"
                "  jne L0\n"
                "  test.32 v2, v2\n"
                "  je L1\n"
                "  exit linked 0x00012000\n"
                "L0:\n"
                "L1:\n"
                "  exit linked 0x00013000\n";
            BJIT_CHECK(settledText(twice, false, 0, 2, 1) == eitherWay);
        });

        const TestCase s_SettlesKept("Settle keeps a read of the flags where its flags register is still what the host's flags hold", []
        {
            const std::string kept =
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  jne L0 by f1\n" +
                std::string(Leaves);
            BJIT_CHECK(settledText(comparing(&nothing), true, 1, 0, 0) == kept);
            // A mov and a copy that is not of the flags leave them.
            const auto leaves = [](Builder& builder, std::uint32_t value, std::uint32_t)
            {
                const std::uint32_t moved = builder.add(bil::Type::I32);
                builder.host(Mov, 32, { virtualOperand(moved, Access::Write), virtualOperand(value, Access::Read) });
                builder.copy(memoryOperand(hostMemory(amd64::Context, 0, 4), Access::Write), virtualOperand(moved, Access::Read));
            };
            BJIT_CHECK(settledText(comparing(leaves), true, 1, 0, 0).find("  jne L0 by f1\n") != std::string::npos);
            // An instruction that writes them does not: the value is made before it.
            const auto writes = [](Builder& builder, std::uint32_t value, std::uint32_t)
            {
                builder.host(Add, 32, { virtualOperand(value, Access::ReadWrite), immediateOperand(1) });
            };
            const std::string tested =
                "  truth v2 = f1 ne\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v2, 0x0\n"
                "  setne.8 v2\n"
                "  add.32 v0, 0x1\n"
                "  test.32 v2, v2\n"
                "  jne L0\n" +
                std::string(Leaves);
            BJIT_CHECK(settledText(comparing(writes), true, 0, 1, 1) == tested);
            // Nor does what has its own way with them: a hook's marker, a copy of the
            // flags. A plain marker leaves them.
            const auto marks = [](Builder& builder, std::uint32_t, std::uint32_t)
            {
                builder.marker({ .Hooked = true });
            };
            const auto passes = [](Builder& builder, std::uint32_t, std::uint32_t)
            {
                builder.marker({});
            };
            BJIT_CHECK(settledText(comparing(passes), true, 1, 0, 0).find("; 0x00000000\n  jne L0 by f1\n") != std::string::npos);
            BJIT_CHECK(settledText(comparing(marks), true, 0, 1, 1).find("; 0x00000000 hooked\n  test.32 v2, v2\n  jne L0\n") != std::string::npos);
            const auto loads = [](Builder& builder, std::uint32_t, std::uint32_t)
            {
                builder.copy(hostOperand(amd64::Flags, Access::Write), memoryOperand(hostMemory(amd64::Context, 0x24, 8), Access::Read));
            };
            BJIT_CHECK(settledText(comparing(loads), true, 0, 1, 1).find("  copy rflags, [r15+0x24]:8\n  test.32 v2, v2\n  jne L0\n") != std::string::npos);
            // A test made for one read writes the flags: what stood before it is read
            // from a value too.
            Block two;
            Builder builder(two);
            const std::uint32_t value = builder.add(bil::Type::I32);
            const std::uint32_t early = builder.flags();
            const std::uint32_t late = builder.flags();
            const std::uint32_t label = builder.label();
            builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
            builder.leaving(early, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
            builder.leaving(late, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(5) });
            builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, early);
            builder.conditional(Jump, Equal, 0, { labelOperand(label) }, NoOperation, late);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            builder.bind(label);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x13000);
            const std::string both =
                "  truth v3 = f1 ne\n"
                "  truth v4 = f2 e\n"
                "  mov.32 v0, 0x5\n"
                "  f1 = cmp.32 v0, 0x4\n"
                "  mov.32 v3, 0x0\n"
                "  setne.8 v3\n"
                "  f2 = cmp.32 v0, 0x5\n"
                "  mov.32 v4, 0x0\n"
                "  sete.8 v4\n"
                "  test.32 v3, v3\n"
                "  jne L0\n"
                "  test.32 v4, v4\n"
                "  jne L0\n" +
                std::string(Leaves);
            BJIT_CHECK(settledText(two, true, 0, 2, 2) == both);
        });

        const TestCase s_SettleFails("Settle fails where an instruction that names no flags register would read a test's flags", []
        {
            // The set reads the add's flags as the block is covered; the jump before it
            // reads the comparison's, which the add wrote over.
            Block block;
            Builder builder(block);
            const std::uint32_t value = builder.add(bil::Type::I32);
            const std::uint32_t flags = builder.flags();
            const std::uint32_t label = builder.label();
            builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
            builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
            builder.host(Add, 32, { virtualOperand(value, Access::ReadWrite), immediateOperand(1) });
            builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, flags);
            builder.conditional(Set, Equal, 8, { virtualOperand(value, Access::ReadWrite) });
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            builder.bind(label);
            builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x13000);
            constexpr std::string_view Defect = "failed: instruction 4: sete names no flags register, and would read the flags of a test made for the read before it";
            BJIT_CHECK(settledText(block, true, 0, 0, 0) == Defect);
            BJIT_CHECK(settledText(block, false, 0, 0, 0) == Defect);
        });

        // What verify finds wrong with the block that build makes, as far as stage, or
        // nothing.
        std::string violationOf(const std::function<void(Block&, Builder&)>& build, BlockStage stage = BlockStage::Covered)
        {
            Block block;
            Builder builder(block);
            build(block, builder);
            const auto verified = verify(block, amd64::host(false), stage);
            return verified ? std::string() : verified.error().Reason;
        }

        const TestCase s_VerifiesFlagsRegisters("The lowering's verifier holds a flags register to one instruction that leaves it, and settled, a read of it to the flags that stand", []
        {
            const auto written = [](Builder& builder, std::uint32_t value, std::uint32_t)
            {
                builder.host(Add, 32, { virtualOperand(value, Access::ReadWrite), immediateOperand(1) });
            };
            const Host& host = amd64::host(false);
            // Covered, a read names what it means; settled, what the flags are.
            BJIT_CHECK(verify(comparing(written), host));
            const auto unsettled = verify(comparing(written), host, BlockStage::Settled);
            BJIT_CHECK(!unsettled && unsettled.error().Reason == "jne reads f1, which the host's flags no longer are");
            BJIT_CHECK(verify(comparing(&nothing), host, BlockStage::Settled));
            // The block ends as comparing's does, after what builds.
            const auto violationWith = [](const std::function<void(Block&, Builder&, std::uint32_t, std::uint32_t, std::uint32_t)>& builds)
            {
                return violationOf([&](Block& block, Builder& builder)
                {
                    const std::uint32_t value = builder.add(bil::Type::I32);
                    const std::uint32_t flags = builder.flags();
                    const std::uint32_t label = builder.label();
                    builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                    builds(block, builder, value, flags, label);
                    builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
                    builder.bind(label);
                    builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x13000);
                });
            };
            BJIT_CHECK(violationWith([](Block&, Builder& builder, std::uint32_t value, std::uint32_t flags, std::uint32_t label)
            {
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, flags);
                builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
            }) == "jne reads f1 before an instruction leaves it");
            BJIT_CHECK(violationWith([](Block&, Builder& builder, std::uint32_t value, std::uint32_t flags, std::uint32_t label)
            {
                builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(5) });
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, flags);
            }) == "f1 is left twice");
            BJIT_CHECK(violationWith([](Block&, Builder& builder, std::uint32_t value, std::uint32_t flags, std::uint32_t label)
            {
                builder.leaving(flags, Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(4) });
                builder.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) });
            }) == "mov names a flags register to leave, and leaves the flags as they were");
            BJIT_CHECK(violationWith([](Block& block, Builder& builder, std::uint32_t value, std::uint32_t flags, std::uint32_t label)
            {
                builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                builder.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                block.Instructions.back().FlagsRead = flags;
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) });
            }) == "test names a flags register to read, and reads no flags");
            // Neither is a general register one, nor one an operand.
            BJIT_CHECK(violationWith([](Block&, Builder& builder, std::uint32_t value, std::uint32_t, std::uint32_t label)
            {
                builder.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, value);
            }) == "jne reads v0 as a flags register, which it is not");
            BJIT_CHECK(violationWith([](Block&, Builder& builder, std::uint32_t value, std::uint32_t, std::uint32_t label)
            {
                builder.leaving(value, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) });
            }) == "cmp leaves v0 as a flags register, which it is not");
            BJIT_CHECK(violationWith([](Block&, Builder& builder, std::uint32_t value, std::uint32_t flags, std::uint32_t label)
            {
                builder.host(Mov, 32, { virtualOperand(flags, Access::Write), immediateOperand(4) });
                builder.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) });
            }) == "f1 is an operand, and a flags register has no place");
            // Only an instruction of the host's names one.
            BJIT_CHECK(violationWith([](Block& block, Builder& builder, std::uint32_t value, std::uint32_t flags, std::uint32_t label)
            {
                builder.marker({});
                block.Instructions.back().FlagsWritten = flags;
                builder.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) });
            }) == "it names a flags register, and is no instruction of the host's");
            // A flags register is left at its instruction's landing only if it is
            // whichever way the label is reached.
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                const std::uint32_t flags = builder.flags();
                const std::uint32_t skips = builder.label();
                const std::uint32_t label = builder.label();
                builder.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                builder.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                builder.conditional(Jump, Equal, 0, { labelOperand(skips) });
                builder.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                builder.bind(skips);
                builder.conditional(Jump, NotEqual, 0, { labelOperand(label) }, NoOperation, flags);
                builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
                builder.bind(label);
                builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x13000);
            }) == "jne reads f1 before an instruction leaves it");
            // A truth is of a general register, a flags register and a condition.
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                const std::uint32_t flags = builder.flags();
                builder.truth(value, NotEqual, flags);
                builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            }) == "a truth has v1 hold what v0 says by condition 5: a general register, a flags register and a condition of amd64's they are not");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                const std::uint32_t value = builder.add(bil::Type::I32);
                const std::uint32_t flags = builder.flags();
                builder.truth(flags, 16, value);
                builder.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            }) == "a truth has v0 hold what v1 says by condition 16: a general register, a flags register and a condition of amd64's they are not");
        });
    }
}
