#include "Check.hpp"

#include <bjit/magnum/T1.hpp>

#include <Zydis/Zydis.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

/// Magnum T1 passes and the contracts of the pass runner.
namespace bjit::tests
{
    namespace
    {
        /// Decodes one i386 instruction at a guest address, as the translator would.
        ///
        /// @param address Its guest address.
        /// @param bytes Its bytes.
        /// @param watched Whether it is watched.
        /// @return The instruction.
        translate::DecodedInstruction Decode(guest::Address address, std::span<const std::uint8_t> bytes, bool watched = false)
        {
            ZydisDecoder decoder;
            ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
            translate::DecodedInstruction decoded;
            BJIT_CHECK(ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, bytes.data(), bytes.size(), &decoded.Instruction, decoded.Operands.data())));
            decoded.Address = address;
            decoded.Watched = watched;
            return decoded;
        }

        /// Asks the encoder for a MOV EAX of an immediate, as a pass making one would.
        ///
        /// @param value The immediate.
        /// @return A request for MOV EAX, value.
        ZydisEncoderRequest MoveToEAX(std::int64_t value)
        {
            ZydisEncoderRequest request{};
            request.machine_mode = ZYDIS_MACHINE_MODE_LEGACY_32;
            request.mnemonic = ZYDIS_MNEMONIC_MOV;
            request.operand_count = 2;
            request.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
            request.operands[0].reg.value = ZYDIS_REGISTER_EAX;
            request.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
            request.operands[1].imm.s = value;
            return request;
        }

        /// Removes each NOP that is not frozen.
        class RemoveNops final : public magnum::GuestPass
        {
        public:
            /// @return The pass's name, as the log and the dump give it.
            std::string_view GetName() const noexcept override
            {
                return "remove nops";
            }

            /// Removes the block's NOPs but those frozen.
            ///
            /// @param block The block's instructions.
            /// @return How many NOPs it removed.
            std::uint32_t Run(std::vector<translate::DecodedInstruction>& block) const override
            {
                return static_cast<std::uint32_t>(std::erase_if(block, [](const translate::DecodedInstruction& instruction)
                {
                    return instruction.Instruction.mnemonic == ZYDIS_MNEMONIC_NOP && !magnum::IsFrozen(instruction);
                }));
            }
        };

        /// Counts MOV EAX, n up by one while n is below three, one step a round, so that it
        /// takes RunT1 rounds to settle.
        class CountUp final : public magnum::GuestPass
        {
        public:
            /// @return The pass's name, as the log and the dump give it.
            std::string_view GetName() const noexcept override
            {
                return "count up";
            }

            /// Counts each MOV EAX, n of the block, but those frozen, up by one.
            ///
            /// @param block The block's instructions.
            /// @return How many instructions it replaced.
            std::uint32_t Run(std::vector<translate::DecodedInstruction>& block) const override
            {
                std::uint32_t changes = 0;
                for (translate::DecodedInstruction& instruction : block)
                {
                    if (magnum::IsFrozen(instruction) || instruction.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV || instruction.Operands[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || instruction.Operands[1].imm.value.s >= 3)
                    {
                        continue;
                    }
                    const std::optional<translate::DecodedInstruction> made = magnum::MakeInstruction(instruction.Address, instruction.Instruction.length, MoveToEAX(instruction.Operands[1].imm.value.s + 1));
                    BJIT_CHECK(made.has_value());
                    instruction = *made;
                    changes++;
                }
                return changes;
            }
        };

        const TestCase MaskedArgument("T1 reads the low word of a masked stack argument and leaves the flag producer intact", []
        {
            static constexpr std::uint8_t Load[] = { 0x8B, 0x44, 0x24, 0x0C };
            static constexpr std::uint8_t Mask[] = { 0x25, 0xF0, 0x0F, 0, 0 };
            std::vector block{ Decode(0x11000, Load), Decode(0x11004, Mask) };
            const auto result = magnum::RunT1(block, magnum::GetT1Passes());
            BJIT_CHECK(result.Changes == 1 && result.Rounds == 2);
            BJIT_CHECK(block[0].Rewritten && block[0].Instruction.mnemonic == ZYDIS_MNEMONIC_MOVZX);
            BJIT_CHECK(block[0].GetNextAddress() == block[1].Address);
            BJIT_CHECK(block[0].Operands[0].reg.value == ZYDIS_REGISTER_EAX);
            BJIT_CHECK(block[0].Operands[1].size == 16 && block[0].Operands[1].mem.disp.value == 12);
            BJIT_CHECK(!block[1].Rewritten && block[1].Instruction.mnemonic == ZYDIS_MNEMONIC_AND);
        });

        const TestCase PreservesFullLoads("T1 keeps observable, unaligned and unrelated loads intact", []
        {
            static constexpr std::uint8_t Load[] = { 0x8B, 0x44, 0x24, 4 };
            static constexpr std::uint8_t Mask[] = { 0x25, 0xFF, 0, 0, 0 };
            static constexpr std::uint8_t Negative[] = { 0x83, 0xE0, 0xFE };
            static constexpr std::uint8_t Other[] = { 0x83, 0xE1, 0x7F };
            static constexpr std::uint8_t High[] = { 0x25, 0, 0, 1, 0 };
            static constexpr std::uint8_t Unaligned[] = { 0x8B, 0x44, 0x24, 3 };
            static constexpr std::uint8_t Heap[] = { 0x8B, 0x41, 4 };
            const auto unchanged = [](translate::DecodedInstruction load, translate::DecodedInstruction mask)
            {
                std::vector block{ load, mask };
                BJIT_CHECK(magnum::RunT1(block, magnum::GetT1Passes()).Changes == 0);
            };
            const auto load = Decode(0x11000, Load);
            auto mask = Decode(0x11004, Mask);
            unchanged(load, Decode(0x11004, Negative));
            unchanged(load, Decode(0x11004, Other));
            unchanged(load, Decode(0x11004, High));
            unchanged(Decode(0x11000, Unaligned), mask);
            unchanged(Decode(0x11001, Heap), mask);
            unchanged(Decode(0x11000, Load, true), mask);
            mask.Hooked = true;
            unchanged(load, mask);
            mask.Hooked = false;
            mask.Ruled = true;
            unchanged(load, mask);
        });

        const TestCase MakesInstructions("Magnum T1 makes instructions that keep the guest's addresses", []
        {
            const std::optional<translate::DecodedInstruction> made = magnum::MakeInstruction(0x11000, 7, MoveToEAX(5));
            BJIT_CHECK(made.has_value());
            BJIT_CHECK(made->Rewritten);
            BJIT_CHECK(made->Address == 0x11000);
            // MOV EAX, imm32 takes five bytes, but it stands for seven of the guest's.
            BJIT_CHECK(made->Instruction.length == 7);
            BJIT_CHECK(made->GetNextAddress() == 0x11007);
            BJIT_CHECK(made->Instruction.mnemonic == ZYDIS_MNEMONIC_MOV);
            BJIT_CHECK(made->Operands[1].imm.value.s == 5);

            std::array<std::uint8_t, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes{};
            BJIT_CHECK(magnum::Encode(*made, bytes) == 5);
            BJIT_CHECK(bytes[0] == 0xB8 && bytes[1] == 5 && bytes[2] == 0);

            ZydisEncoderRequest longMode = MoveToEAX(5);
            longMode.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
            BJIT_CHECK(!magnum::MakeInstruction(0x11000, 5, longMode).has_value());
        });

        const TestCase RunsToFixedPoint("Magnum T1 runs its passes until they change nothing", []
        {
            static constexpr std::uint8_t Nop[] = { 0x90 };
            static constexpr std::uint8_t MoveOne[] = { 0xB8, 1, 0, 0, 0 };
            static constexpr std::uint8_t Return[] = { 0xC3 };
            std::vector<translate::DecodedInstruction> block{
                Decode(0x11000, Nop),
                Decode(0x11001, MoveOne),
                Decode(0x11006, Nop, true),
                Decode(0x11007, Nop),
                Decode(0x11008, Return),
            };
            const RemoveNops removeNops;
            const CountUp countUp;
            const std::array<const magnum::GuestPass*, 2> passes{ &removeNops, &countUp };
            const magnum::T1Result result = magnum::RunT1(block, passes);

            // Two NOPs go, the watched one stays; MOV EAX, 1 becomes 3 in two rounds, and a
            // third finds nothing to change.
            BJIT_CHECK(block.size() == 3);
            BJIT_CHECK(block[0].Address == 0x11001 && block[0].Rewritten && block[0].Operands[1].imm.value.s == 3);
            BJIT_CHECK(block[1].Address == 0x11006 && block[1].Watched && !block[1].Rewritten);
            BJIT_CHECK(block[2].Instruction.mnemonic == ZYDIS_MNEMONIC_RET);
            BJIT_CHECK(result.Rounds == 3);
            BJIT_CHECK(result.Changes == 4);
            BJIT_CHECK(result.ByPass.size() == 2);
            BJIT_CHECK(result.ByPass[0].first == "remove nops" && result.ByPass[0].second == 2);
            BJIT_CHECK(result.ByPass[1].first == "count up" && result.ByPass[1].second == 2);
        });

        const TestCase FreezesWhatOthersSee("Magnum T1 freezes what hooks, rules and exits depend on", []
        {
            static constexpr std::uint8_t Nop[] = { 0x90 };
            static constexpr std::uint8_t Jump[] = { 0xEB, 0x00 };
            translate::DecodedInstruction hooked = Decode(0x11000, Nop);
            hooked.Hooked = true;
            translate::DecodedInstruction ruled = Decode(0x11000, Nop);
            ruled.Ruled = true;
            BJIT_CHECK(magnum::IsFrozen(hooked));
            BJIT_CHECK(magnum::IsFrozen(ruled));
            BJIT_CHECK(magnum::IsFrozen(Decode(0x11000, Nop, true)));
            BJIT_CHECK(magnum::IsFrozen(Decode(0x11000, Jump)));
            BJIT_CHECK(!magnum::IsFrozen(Decode(0x11000, Nop)));

            std::vector<translate::DecodedInstruction> block{ Decode(0x11000, Nop) };
            const magnum::T1Result none = magnum::RunT1(block, {});
            BJIT_CHECK(none.Rounds == 0 && none.Changes == 0 && block.size() == 1);
        });
    }
}
