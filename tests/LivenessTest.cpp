#include "Check.hpp"

#include "lower/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Liveness.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"

#include <cstdint>
#include <functional>

namespace bjit::tests
{
    namespace
    {
        using namespace lower;

        constexpr std::uint16_t Mov = amd64::codeOf(amd64::Code::Mov);
        constexpr std::uint16_t Test = amd64::codeOf(amd64::Code::Test);
        constexpr std::uint16_t Jump = amd64::codeOf(amd64::Code::JumpIf);
        constexpr std::uint8_t Equal = amd64::conditionOf(amd64::Condition::Equal);

        // EAX's home and EBX's among amd64's: a call of the host's functions changes the
        // first by either platform's convention, and not the second.
        constexpr std::size_t First = 0;
        constexpr std::size_t Kept = 3;
        constexpr HostRegister FirstRegister{ RegisterClass::General, 0 };
        constexpr HostRegister KeptRegister{ RegisterClass::General, 3 };

        Liveness livenessOf(const std::function<void(Builder&)>& build)
        {
            Block block;
            Builder builder(block);
            build(builder);
            return liveness(block, amd64::host(false));
        }

        const TestCase s_Homes("amd64's homes are where the liveness tests take them to be", []
        {
            const Host& host = amd64::host(false);
            BJIT_CHECK(host.Homes.size() <= Liveness::MaskBits);
            BJIT_CHECK(host.Homes[First].Register == FirstRegister && host.Clobbered(FirstRegister));
            BJIT_CHECK(host.Homes[Kept].Register == KeptRegister && !host.Clobbered(KeptRegister));
        });

        const TestCase s_ReadsRegisters("Liveness has a virtual register needed up to the last instruction that reads it, as an operand or as an address", []
        {
            const Liveness found = livenessOf([](Builder& b)
            {
                const std::uint32_t address = b.add(bil::Type::I32);
                const std::uint32_t value = b.add(bil::Type::I32);
                const std::uint32_t unread = b.add(bil::Type::I32);
                const std::uint32_t landing = b.label();
                b.host(Mov, 32, { virtualOperand(address, Access::Write), immediateOperand(0x1000) });
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.host(Mov, 32, { virtualOperand(unread, Access::Write), virtualOperand(value, Access::Read) });
                b.host(Mov, 32, { memoryOperand(guestMemory(address, 4), Access::Write), virtualOperand(value, Access::Read) }, NoOperation, landing);
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
                b.bind(landing);
                b.exit(ExitCode::Stopped, ExitCondition::Always);
            });
            BJIT_CHECK(found.LastRead.size() == 3 && found.LastRead[0] == 3 && found.LastRead[1] == 3 && found.LastRead[2] == NeverRead);
            BJIT_CHECK(found.readAfter(1, 2) && !found.readAfter(1, 3) && !found.readAfter(2, 2));
        });

        const TestCase s_FreesHomes("Liveness has a home free between the last read of it and the copy that writes it, and live where a linked exit, a landing or a hook finds it", []
        {
            // Read, then written before the block leaves by a linked jump, which every
            // home is live at.
            const Liveness written = livenessOf([](Builder& b)
            {
                const std::uint32_t old = b.add(bil::Type::I32);
                const std::uint32_t made = b.add(bil::Type::I32);
                b.copy(virtualOperand(old, Access::Write), hostOperand(FirstRegister, Access::Read));
                b.host(Mov, 32, { virtualOperand(made, Access::Write), immediateOperand(5) });
                b.copy(hostOperand(FirstRegister, Access::Write), virtualOperand(made, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(written.homeFree(First, 0, 1) && written.homeLiveAfter(First, 2));
            BJIT_CHECK(!written.homeFree(Kept, 0, 1) && written.homeLiveAfter(Kept, 0));
            BJIT_CHECK(!written.homeLiveAfter(First, 3) && !written.homeLiveAfter(Kept, 3));

            // An access that may fault between them goes on at the landing, which reads
            // the home as it was.
            const Liveness faulting = livenessOf([](Builder& b)
            {
                const std::uint32_t address = b.add(bil::Type::I32);
                const std::uint32_t loaded = b.add(bil::Type::I32);
                const std::uint32_t landing = b.label();
                b.copy(virtualOperand(address, Access::Write), hostOperand(FirstRegister, Access::Read));
                b.host(Mov, 32, { virtualOperand(loaded, Access::Write), memoryOperand(guestMemory(address, 4), Access::Read) }, NoOperation, landing);
                b.copy(hostOperand(FirstRegister, Access::Write), virtualOperand(loaded, Access::Read));
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
                b.bind(landing);
                b.copy(memoryOperand(hostMemory(amd64::Context, 0x10, 4), Access::Write), hostOperand(FirstRegister, Access::Read));
                b.exit(ExitCode::Stopped, ExitCondition::Always);
            });
            // A fault writes nothing, so the access itself may write the home.
            BJIT_CHECK(faulting.homeLiveAfter(First, 0) && !faulting.homeFree(First, 0, 1) && faulting.homeFree(First, 1, 1));
            // The landing reads only that home, and leaves by the context.
            BJIT_CHECK(!faulting.homeLiveAfter(Kept, 4) && !faulting.homeLiveAfter(First, 5));

            // A jump goes past the write: the home is live before it for what reads it
            // after the label, and free on the way that falls through.
            const Liveness jumped = livenessOf([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                const std::uint32_t read = b.add(bil::Type::I32);
                const std::uint32_t label = b.label();
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.host(Test, 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) });
                b.conditional(Jump, Equal, 0, { labelOperand(label) });
                b.host(Mov, 32, { virtualOperand(read, Access::Write), immediateOperand(6) });
                b.copy(hostOperand(FirstRegister, Access::Write), virtualOperand(value, Access::Read));
                b.bind(label);
                b.copy(virtualOperand(read, Access::Write), hostOperand(FirstRegister, Access::Read));
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(jumped.homeLiveAfter(First, 1) && jumped.homeLiveAfter(First, 2));
            BJIT_CHECK(!jumped.homeLiveAfter(First, 3) && jumped.homeLiveAfter(First, 4) && !jumped.homeLiveAfter(First, 6));

            // A call leaves nothing in the homes it may change, and a hooked instruction
            // is seen with every home.
            const Liveness called = livenessOf([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.call({}, std::nullopt, {}, NoOperation);
                b.marker({ .At = 0x11000, .Next = 0x11002, .Hooked = false, .Watched = false });
                b.exit(ExitCode::Linked, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(!called.homeLiveAfter(First, 0) && called.homeLiveAfter(Kept, 0));
            BJIT_CHECK(called.homeLiveAfter(First, 1) && called.homeLiveAfter(First, 2));
            const Liveness hooked = livenessOf([](Builder& b)
            {
                const std::uint32_t value = b.add(bil::Type::I32);
                b.host(Mov, 32, { virtualOperand(value, Access::Write), immediateOperand(5) });
                b.marker({ .At = 0x11000, .Next = 0x11002, .Hooked = true, .Watched = false });
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
            });
            BJIT_CHECK(hooked.homeLiveAfter(First, 0) && hooked.homeLiveAfter(Kept, 0) && !hooked.homeLiveAfter(First, 1));
        });

        const TestCase s_LivesAtLabels("Liveness has a virtual register live at a label where a way on from it reads the register before writing it", []
        {
            const Liveness found = livenessOf([](Builder& b)
            {
                const std::uint32_t tested = b.add(bil::Type::I32);
                const std::uint32_t sum = b.add(bil::Type::I32);
                const std::uint32_t unread = b.add(bil::Type::I32);
                const std::uint32_t label = b.label();
                const std::uint32_t landing = b.label();
                b.host(Mov, 32, { virtualOperand(tested, Access::Write), immediateOperand(0x1000) });
                b.host(Mov, 32, { virtualOperand(sum, Access::Write), immediateOperand(6) });
                b.host(Mov, 32, { virtualOperand(unread, Access::Write), immediateOperand(7) });
                b.host(Test, 32, { virtualOperand(tested, Access::Read), virtualOperand(tested, Access::Read) });
                b.conditional(Jump, Equal, 0, { labelOperand(label) });
                b.host(Mov, 32, { virtualOperand(sum, Access::Write), virtualOperand(tested, Access::Read) });
                b.bind(label);
                // Written before it is read again: read after the label, and not live at it.
                b.host(Mov, 32, { virtualOperand(tested, Access::Write), immediateOperand(0x2000) });
                b.host(Mov, 32, { memoryOperand(guestMemory(tested, 4), Access::Write), virtualOperand(sum, Access::Read) }, NoOperation, landing);
                b.exit(ExitCode::Dispatched, ExitCondition::Always, NoOperation, 0x12000);
                b.bind(landing);
                b.exit(ExitCode::Stopped, ExitCondition::Always);
            });
            BJIT_CHECK(found.LabelWords == 1 && found.AtLabel.size() == 2);
            BJIT_CHECK(found.liveAt(0, 1) && !found.liveAt(0, 0) && !found.liveAt(0, 2));
            BJIT_CHECK(found.readAfter(0, 6));
            // The landing reads none.
            BJIT_CHECK(!found.liveAt(1, 0) && !found.liveAt(1, 1) && !found.liveAt(1, 2));
        });
    }
}
