#include "Check.hpp"

#include "execute/ThreadContext.hpp"
#include "lower/Block.hpp"
#include "lower/Builder.hpp"
#include "lower/Printer.hpp"
#include "lower/Verifier.hpp"
#include "lower/amd64/Host.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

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
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "instructions follow an exit always taken");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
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
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "a copy is between registers of two classes");
            BJIT_CHECK(violationOf([](Block&, Builder& builder)
            {
                builder.copy(contextField(0, 4), contextField(4, 4));
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "a copy has no register");
            BJIT_CHECK(violationOf([](Block& block, Builder& builder)
            {
                builder.marker({});
                block.Instructions.back().Detail = 7;
                builder.exit(ExitCode::Recorded, ExitCondition::Always);
            }) == "marker 7 is not in the block");
        });
    }
}
