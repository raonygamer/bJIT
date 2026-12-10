#include "Check.hpp"

#include "lower/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Dependence.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"

#include <cstdint>
#include <format>
#include <functional>
#include <string>
#include <vector>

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
        constexpr std::uint16_t MoveIf = amd64::codeOf(amd64::Code::MoveIf);
        constexpr std::uint16_t Jump = amd64::codeOf(amd64::Code::JumpIf);
        constexpr std::uint8_t Equal = amd64::conditionOf(amd64::Condition::Equal);
        constexpr std::uint8_t NotEqual = amd64::conditionOf(amd64::Condition::NotEqual);

        // The dependence of the block that build makes, as text: each group's first
        // instruction and count, then the groups it depends on.
        std::string dependenceOf(const std::function<void(Builder&)>& build, Dependence* found = nullptr)
        {
            Block block;
            Builder builder(block);
            build(builder);
            const Dependence dependence = lower::dependence(block, amd64::host(false));
            std::string text;
            for (std::uint32_t group = 0; group < dependence.groupCount(); group++)
            {
                text += std::format("{}+{}:", dependence.Starts[group], dependence.Starts[group + 1] - dependence.Starts[group]);
                for (const std::uint32_t earlier : dependence.earlierOf(group))
                {
                    text += std::format(" {}", earlier);
                }
                text += "\n";
            }
            if (found != nullptr)
            {
                *found = dependence;
            }
            return text;
        }

        Operand context(std::int32_t offset, std::uint8_t size, Access access)
        {
            return memoryOperand(hostMemory(amd64::Context, offset, size), access);
        }

        const TestCase s_OrdersData("Dependence orders an instruction after what writes the registers it reads, and after what reads those it writes", []
        {
            Dependence found;
            const std::string text = dependenceOf([](Builder& b)
            {
                const std::uint32_t left = b.add(bil::Type::I32);
                const std::uint32_t right = b.add(bil::Type::I32);
                const std::uint32_t sum = b.add(bil::Type::I32);
                b.host(Mov, 32, { virtualOperand(left, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { virtualOperand(right, Access::Write), immediateOperand(6) });
                b.copy(virtualOperand(sum, Access::Write), virtualOperand(left, Access::Read));
                b.host(Add, 32, { virtualOperand(sum, Access::ReadWrite), virtualOperand(right, Access::Read) });
                // A write of what was read: after the reader, and the writer before it.
                b.host(Mov, 32, { virtualOperand(right, Access::Write), immediateOperand(7) });
            }, &found);
            BJIT_CHECK(text == "0+1:\n1+1:\n2+1: 0\n3+1: 1 2\n4+1: 1 3\n");
            // The two movs either way; the copy before neither it depends on.
            BJIT_CHECK(holds(found, std::vector<std::uint32_t>{ 0, 1, 2, 3, 4 }));
            BJIT_CHECK(holds(found, std::vector<std::uint32_t>{ 1, 0, 2, 3, 4 }));
            BJIT_CHECK(!holds(found, std::vector<std::uint32_t>{ 2, 0, 1, 3, 4 }));
            BJIT_CHECK(!holds(found, std::vector<std::uint32_t>{ 0, 1, 2, 4, 3 }));
            // Every group, once.
            BJIT_CHECK(!holds(found, std::vector<std::uint32_t>{ 0, 1, 2, 3 }));
            BJIT_CHECK(!holds(found, std::vector<std::uint32_t>{ 0, 1, 2, 3, 3 }));
            BJIT_CHECK(!holds(found, std::vector<std::uint32_t>{ 0, 1, 2, 3, 5 }));
        });

        const TestCase s_GroupsFlags("Dependence keeps an instruction that reads the flags by no name with the one that wrote them, and orders one that names a flags register only after what leaves it", []
        {
            Dependence found;
            const std::string text = dependenceOf([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                const std::uint32_t truth = b.add(bil::Type::I1);
                const std::uint32_t other = b.add(bil::Type::I32);
                const std::uint32_t flags = b.flags();
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { virtualOperand(truth, Access::Write), immediateOperand(0) });
                b.leaving(flags, Compare, 32, { virtualOperand(value, Access::Read), immediateOperand(4) });
                b.conditional(Set, Equal, 8, { virtualOperand(truth, Access::ReadWrite) });
                // Writes the flags, and is nothing to the read after it that names them.
                b.host(Mov, 32, { virtualOperand(other, Access::Write), immediateOperand(1) });
                b.host(Add, 32, { virtualOperand(other, Access::ReadWrite), immediateOperand(1) });
                b.conditional(MoveIf, NotEqual, 32, { virtualOperand(other, Access::ReadWrite), virtualOperand(value, Access::Read) }, NoOperation, flags);
            }, &found);
            BJIT_CHECK(text == "0+1:\n1+1:\n2+2: 0 1\n4+1:\n5+1: 3\n6+1: 0 2 4\n");
            // The comparison and its set go after the add, whole.
            BJIT_CHECK(holds(found, std::vector<std::uint32_t>{ 0, 1, 3, 4, 2, 5 }));
            BJIT_CHECK(!holds(found, std::vector<std::uint32_t>{ 0, 1, 3, 4, 5, 2 }));
        });

        const TestCase s_OrdersMemory("Dependence orders accesses to the context by the bytes they share, to other memory as one place, and nothing that writes memory across an access that may fault", []
        {
            const std::string spans = dependenceOf([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { context(0x10, 4, Access::Write), virtualOperand(value, Access::Read) });
                // Shares a byte with the write; the next shares none; the last writes
                // over the read.
                b.host(Mov, 8, { virtualOperand(value, Access::Write), context(0x13, 1, Access::Read) });
                b.host(Mov, 32, { context(0x14, 4, Access::Write), virtualOperand(value, Access::Read) });
                b.host(Mov, 16, { context(0x12, 2, Access::Write), immediateOperand(1) });
            });
            BJIT_CHECK(spans == "0+1:\n1+1: 0\n2+1: 0 1\n3+1: 2\n4+1: 1 2\n");
            const std::string faults = dependenceOf([](Builder& b)
            {
                const std::uint32_t address = b.add(bil::Type::I32);
                const std::uint32_t loaded = b.add(bil::Type::I32);
                const std::uint32_t other = b.add(bil::Type::I32);
                const std::uint32_t landing = b.label();
                b.host(Mov, 32, { virtualOperand(address, Access::Write), immediateOperand(0x20000) });
                b.host(Mov, 32, { context(0x10, 4, Access::Write), immediateOperand(1) });
                b.host(Mov, 32, { virtualOperand(loaded, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) }, NoOperation, landing);
                // A register's computation crosses the load; a write of the context does
                // not, nor a store, which follows the load as memory's too.
                b.host(Mov, 32, { virtualOperand(other, Access::Write), immediateOperand(2) });
                b.host(Mov, 32, { context(0x20, 4, Access::Write), immediateOperand(3) });
                b.host(Mov, 32, { memoryOperand(guestMemory(address, 4), Access::Write), virtualOperand(other, Access::Read) }, NoOperation, landing);
                b.bind(landing);
                b.exit(ExitCode::Stopped, ExitCondition::Always);
            });
            BJIT_CHECK(faults == "0+1:\n1+1:\n2+1: 0 1\n3+1:\n4+1: 2\n5+1: 0 2 3 4\n6+1: 0 1 2 3 4 5\n7+1: 6\n");
        });

        const TestCase s_OrdersHomes("Dependence orders copies of a home register as of a place, with what writes guest state, and lets nothing cross a copy of another register of the host's", []
        {
            const HostRegister first{ RegisterClass::General, 0 };
            const HostRegister second{ RegisterClass::General, 1 };
            const std::string text = dependenceOf([&](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                const std::uint32_t other = b.add(bil::Type::I32);
                const std::uint32_t address = b.add(bil::Type::I32);
                const std::uint32_t loaded = b.add(bil::Type::I32);
                const std::uint32_t landing = b.label();
                b.copy(context(0x10, 4, Access::Write), hostOperand(first, Access::Read));
                b.host(Mov, 32, { virtualOperand(value, Access::Write), context(0x10, 4, Access::Read) });
                b.copy(hostOperand(second, Access::Write), virtualOperand(value, Access::Read));
                b.copy(virtualOperand(other, Access::Write), hostOperand(second, Access::Read));
                b.copy(virtualOperand(address, Access::Write), hostOperand(first, Access::Read));
                // The access may fault: the home written after it stays after it.
                b.host(Mov, 32, { virtualOperand(loaded, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) }, NoOperation, landing);
                b.copy(hostOperand(first, Access::Write), virtualOperand(loaded, Access::Read));
                b.copy(hostOperand(amd64::ExitTarget, Access::Write), virtualOperand(other, Access::Read));
                b.exit(ExitCode::Indirect, ExitCondition::Always);
                b.bind(landing);
                b.exit(ExitCode::Stopped, ExitCondition::Always);
            });
            BJIT_CHECK(text == "0+1:\n1+1: 0\n2+1: 1\n3+1: 2\n4+1:\n5+1: 0 2 4\n6+1: 0 4 5\n7+1: 0 1 2 3 4 5 6\n8+1: 7\n9+1: 8\n10+1: 9\n");
        });

        const TestCase s_OrdersPoints("Dependence lets nothing cross a marker, a jump or a label, and keeps a jump with the test it reads", []
        {
            const std::string text = dependenceOf([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                const std::uint32_t other = b.add(bil::Type::I32);
                const std::uint32_t label = b.label();
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.marker({});
                b.host(Mov, 32, { virtualOperand(other, Access::Write), immediateOperand(6) });
                b.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                b.conditional(Jump, Equal, 0, { labelOperand(label) });
                b.host(Mov, 32, { virtualOperand(other, Access::Write), immediateOperand(7) });
                b.bind(label);
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(text == "0+1:\n1+1: 0\n2+1: 1\n3+2: 0 1 2\n5+1: 2 3\n6+1: 3 4\n7+1: 5\n");
        });
    }
}
