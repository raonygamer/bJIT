#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Machine.hpp>
#include <bjit/translate/Rule.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

/// Translation rules: their x86-64 code in place of the instructions they take.
namespace bjit::tests
{
    namespace
    {
        /// A rule of count instructions at address, translated by body.
        class TestRule final : public translate::Rule
        {
        public:
            /// Emits the rule's code, as Translate does.
            using Body = std::function<bool(translate::RuleEmitter&)>;

#if defined(__aarch64__)
            guest::Address CallSite = 0; ///< Optional direct call to take when the entry matches.
#endif

            /// Makes a rule.
            ///
            /// @param address The guest address of the first instruction it takes.
            /// @param count How many instructions it takes.
            /// @param body Emits its code, or declines by returning false.
            TestRule(guest::Address address, std::uint32_t count, Body body) :
                address(address),
                count(count),
                body(std::move(body))
            {
            }

            /// @return The rule's name, as the log gives it.
            std::string_view GetName() const noexcept override
            {
                return "test";
            }

            /// Takes the instructions at its address.
            ///
            /// @param context The instruction the translator asks about.
            /// @return How many instructions the rule takes: count at its address, else none.
            std::uint32_t Match(const translate::RuleContext& context) const override
            {
#if defined(__aarch64__)
                if (context.GetInstruction().Address == CallSite)
                    return InlineCall;
#endif
                return context.GetInstruction().Address == address ? count : 0;
            }

            /// Emits the rule's code with body.
            ///
            /// @param emitter Where the code goes.
            /// @return What body returns: whether it emitted the code, or declined.
            bool Translate(translate::RuleEmitter& emitter, std::uint32_t) const override
            {
                return body(emitter);
            }

        private:
            guest::Address address; ///< The guest address of the first instruction it takes.
            std::uint32_t count;    ///< How many instructions it takes.
            Body body;              ///< Emits its code.
        };

        /// Loads code as the entry point of a synthetic image, without running it.
        ///
        /// @param main The machine code for .text.
        /// @return The machine, with the image loaded or a failed check recorded.
        guest::Machine LoadCode(std::span<const std::uint8_t> main)
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            std::ranges::copy(main, code.begin());
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(code)).value()));
            return machine;
        }

        /// Runs the image loaded, checking that its thread exits.
        ///
        /// @param machine The machine with the image loaded.
        /// @return Where the run stopped, or nothing where it failed.
        std::optional<guest::StopInfo> Run(guest::Machine& machine)
        {
            auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        /// Gives EAX at a stop, to compare with what the code should leave there.
        ///
        /// @param stop The stop, or nothing where the run failed.
        /// @return EAX, or 0xDEADBEEF where there is no stop.
        std::uint32_t EAXOf(const std::optional<guest::StopInfo>& stop)
        {
            return stop ? stop->Registers.EAX : 0xDEADBEEF;
        }

        /// Where the code starts.
        constexpr guest::Address Text = SyntheticXBE::TextAddress;

        /// Adds 5 and 3 into EAX and EBX, with the add at Text + 5 for a rule to take.
        constexpr std::uint8_t Add[] = {
            0xB8, 0x05, 0x00, 0x00, 0x00,       // mov eax, 5
            0x83, 0xC0, 0x03,                   // add eax, 3 (ruled)
            0x89, 0xC3,                         // mov ebx, eax
            0xC3,                               // ret
        };

        const TestCase Registers("A rule's code changes the guest's registers in place of its instructions", []
        {
            guest::Machine machine = LoadCode(Add);
            const auto id = machine.AddTranslationRule(std::make_shared<TestRule>(Text + 5, 1, [](translate::RuleEmitter& emitter)
            {
                const auto eax = emitter.GetHostRegister(ZYDIS_REGISTER_EAX);
#if defined(__aarch64__)
                emitter.GetAssembler().mov(asmjit::a64::w8, 10);
                emitter.GetAssembler().mul(eax, eax, asmjit::a64::w8);
#else
                emitter.GetAssembler().imul(eax, eax, 10);
#endif
                return true;
            }));
            BJIT_CHECK(!machine.InspectTranslation(Text));
            BJIT_CHECK(!machine.EmitBlock(0));
            const auto emitted = machine.EmitBlock(Text);
            BJIT_CHECK(emitted && machine.EmitBlock(Text)->Code == emitted->Code);
            const auto view = machine.InspectTranslation(Text);
            BJIT_CHECK(view && view->Host == reinterpret_cast<std::uintptr_t>(emitted->Code));
            BJIT_CHECK(!view->Code.empty() && view->Code.size() <= emitted->Size && view->Instructions.size() == 4);
            BJIT_CHECK(view->Changes.size() == 1 && view->Changes[0].Stage == guest::TranslationStage::Rule);
            BJIT_CHECK(machine.GetTranslationContaining(Text + 8)->Entry == Text);
            BJIT_CHECK(!machine.GetTranslationContaining(Text + 6));
            BJIT_CHECK(!machine.GetTranslationContaining(0));
            BJIT_CHECK(view->Changes[0].First == Text + 5 && view->Changes[0].Detail == "test");
            const auto stop = Run(machine);
            BJIT_CHECK(EAXOf(stop) == 50);
            BJIT_CHECK(stop && stop->Registers.EBX == 50);
            BJIT_CHECK(machine.SetTranslationRuleEnabled(id, false));
            const auto disabled = machine.GetTranslationRules();
            BJIT_CHECK(disabled.size() == 1 && disabled[0].ID == id && disabled[0].Name == "test" && !disabled[0].Enabled);
            BJIT_CHECK(EAXOf(Run(machine)) == 50);
            BJIT_CHECK(machine.InspectTranslation(Text)->Changes.size() == 1);
            BJIT_CHECK(machine.EmitBlock(Text + 8));
            BJIT_CHECK(machine.GetTranslationContaining(Text + 8)->Entry == Text + 8);
            BJIT_CHECK(machine.RetireBlocks(std::array{ Text, Text }) == 1);
            BJIT_CHECK(!machine.InspectTranslation(Text) && machine.InspectTranslation(Text + 8));
            BJIT_CHECK(EAXOf(Run(machine)) == 8);
            BJIT_CHECK(machine.InspectTranslation(Text)->Changes.empty());
            BJIT_CHECK(view->Changes[0].Detail == "test");
            BJIT_CHECK(machine.SetTranslationRuleEnabled(id, true));
            machine.Retranslate(Text, 1);
            BJIT_CHECK(EAXOf(Run(machine)) == 50);
            BJIT_CHECK(machine.SetTranslationRuleEnabled(id, false));
            BJIT_CHECK(machine.RemoveTranslationRule(id));
            BJIT_CHECK(!machine.SetTranslationRuleEnabled(id, true));
            BJIT_CHECK(machine.GetTranslationRules().empty());
        });

        const TestCase Inspection("Plain lowering never invokes a rule or republishes the cached block", []
        {
            auto machine = LoadCode(Add);
            std::uint32_t calls = 0;
            const auto id = machine.AddTranslationRule(std::make_shared<TestRule>(Text + 5, 2, [&](translate::RuleEmitter& emitter)
            {
                ++calls;
                constexpr std::array<std::byte, 32> Data = {};
                emitter.AddConstant(Data, 16);
                emitter.GetAssembler().nop();
                return true;
            }));
            const auto emitted = machine.EmitBlock(Text);
            BJIT_CHECK(emitted && calls == 1);
            guest::TranslationView plain = {};
            const auto view = machine.InspectTranslation(Text, false, &plain);
            BJIT_CHECK(view && view->Instructions.size() == 3 && plain.Instructions.size() == 4);
            BJIT_CHECK(view->Code.size() + 32 <= emitted->Size);
            BJIT_CHECK(plain.Instructions[2].second == Text + 8 && plain.Code != view->Code);
            BJIT_CHECK(calls == 1 && machine.GetTranslationAt(Text)->Code == emitted->Code);
            BJIT_CHECK(machine.SetTranslationRuleEnabled(id, false));
            const auto disabled = machine.InspectTranslation(Text, false, &plain);
            BJIT_CHECK(disabled && disabled->Code == view->Code && plain.Instructions.size() == 4);
            BJIT_CHECK(machine.RemoveTranslationRule(id));
            BJIT_CHECK(!machine.InspectTranslation(Text, false, &plain) && plain.Code.empty());
            BJIT_CHECK(view->Changes[0].Detail == "test");
        });

        const TestCase Declined("A rule that declines leaves its instructions as they are", []
        {
            guest::Machine machine = LoadCode(Add);
            machine.AddTranslationRule(std::make_shared<TestRule>(Text + 5, 1, [](translate::RuleEmitter&)
            {
                return false;
            }));
            BJIT_CHECK(EAXOf(Run(machine)) == 8);
            BJIT_CHECK(machine.InspectTranslation(Text)->Changes.empty());
        });

        /// Returns 7 in EAX, with the ret at Text + 5 for a rule to take.
        constexpr std::uint8_t Return[] = {
            0xB8, 0x07, 0x00, 0x00, 0x00,       // mov eax, 7
            0xC3,                               // ret (ruled)
        };

        /// A rule returning directly observes and can replace the guest's packed PF.
        const TestCase RuleParity("Rules receive and return packed parity", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0, // xor eax, eax
                0xC3,       // ret
            };
            guest::Machine machine = LoadCode(Code);
            machine.AddTranslationRule(std::make_shared<TestRule>(Text + 2, 1, [](translate::RuleEmitter& emitter)
            {
                auto& a = emitter.GetAssembler();
#if defined(__aarch64__)
                a.ubfx(asmjit::a64::w0, asmjit::a64::w21, 2, 1);
                a.bfc(asmjit::a64::w21, 2, 1);
#else
                a.setp(asmjit::x86::al);
                a.test(asmjit::x86::al, asmjit::x86::al);
#endif
                emitter.ReturnFromFunction(0);
                return true;
            }));
            const auto stop = Run(machine);
            BJIT_CHECK(EAXOf(stop) == 1);
            BJIT_CHECK(stop && !(stop->Registers.EFLAGS & 4));
        });

#if defined(__aarch64__)
        const TestCase Getter("A direct getter keeps the return slot, carry and callee observers", []
        {
            constexpr std::uint8_t Code[] = {
                0x6A, 0x29,                    // push 41
                0xF9,                          // stc
                0xE8, 0x09, 0, 0, 0,           // call getter
                0x8B, 0x54, 0x24, 0xFC,        // mov edx, [esp-4]
                0x59,                          // pop ecx
                0x83, 0xD0, 0,                 // adc eax, 0
                0xC3,                          // ret
                0x8B, 0x44, 0x24, 4,           // getter: mov eax, [esp+4]
                0xC3,                          // ret
            };
            constexpr auto Target = Text + 17;
            const auto mode = magnum::GetMode();
            magnum::SetMode(magnum::Mode::AtTranslation);
            auto machine = LoadCode(Code);
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Registers.EAX == 42 && stop->Registers.ECX == 41 && stop->Registers.EDX == Text + 8);
            BJIT_CHECK(!machine.GetTranslationAt(Target));
            machine.Retranslate(Target + 3, 1);
            BJIT_CHECK(!machine.GetTranslationAt(Text));
            BJIT_CHECK(EAXOf(Run(machine)) == 42);
            const auto id = machine.AddTranslationRule(std::make_shared<TestRule>(Target, 1, [](translate::RuleEmitter& emitter)
            {
                emitter.GetAssembler().mov(asmjit::a64::w0, 12);
                return true;
            }));
            BJIT_CHECK(EAXOf(Run(machine)) == 13);
            BJIT_CHECK(machine.RemoveTranslationRule(id));
            BJIT_CHECK(EAXOf(Run(machine)) == 42);
            bool observed = false;
            machine.GetHookManager().HookInstruction(Target + 4, [&](hook::InstructionContext&)
            {
                observed = true;
            });
            BJIT_CHECK(!machine.GetTranslationAt(Text));
            BJIT_CHECK(EAXOf(Run(machine)) == 42 && observed);

            magnum::SetMode(mode);
        });

        const TestCase InlineConversion("A conversion consumes the caller's float until the helper is observed", []
        {
            constexpr std::uint8_t Code[] = {
                0xD9, 0xE8,                     // fld1
                0xD9, 0xE8,                     // fld1
                0xD9, 0xE0,                     // fchs
                0xF9,                           // stc
                0xE8, 0x06, 0, 0, 0,            // call helper
                0x83, 0xD0, 0,                  // adc eax, 0
                0xDD, 0xD8,                     // fstp st0
                0xC3,                           // ret
                0x8D, 0x64, 0x24, 0xF8,         // helper: lea esp, [esp-8]
                0xDD, 0x0C, 0x24,               // fisttp qword ptr [esp]
                0x58,                           // pop eax
                0x5A,                           // pop edx
                0xC3,                           // ret
            };
            constexpr auto Target = Text + 18;
            const auto mode = magnum::GetMode();
            magnum::SetMode(magnum::Mode::AtTranslation);
            auto machine = LoadCode(Code);
            auto rule = std::make_shared<TestRule>(Target, 5, [](translate::RuleEmitter& emitter)
            {
                auto& a = emitter.GetAssembler();
                const auto value = emitter.TruncateFloat();
                a.mov(asmjit::a64::w0, value.w());
                a.lsr(asmjit::a64::x2, value, 32);
                if (emitter.GetInstruction().Address == Target)
                    emitter.ReturnFromFunction(0);
                return true;
            });
            rule->CallSite = Text + 7;
            machine.AddTranslationRule(rule);
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Registers.EAX == 0 && stop->Registers.EDX == 0xFFFFFFFFu);
            const auto caller = machine.InspectTranslation(Text);
            BJIT_CHECK(caller && std::ranges::any_of(caller->Changes, [](const auto& change)
            {
                return change.Stage == guest::TranslationStage::Rule && change.First == Text + 7;
            }));
            machine.Retranslate(Target + 1, 1);
            BJIT_CHECK(!machine.GetTranslationAt(Text));
            BJIT_CHECK(EAXOf(Run(machine)) == 0);
            bool observed = false;
            machine.GetHookManager().HookInstruction(Target + 4, [&](hook::InstructionContext&)
            {
                observed = true;
            });
            BJIT_CHECK(!machine.GetTranslationAt(Text));
            BJIT_CHECK(EAXOf(Run(machine)) == 0 && observed);
            magnum::SetMode(mode);
        });
#endif

        const TestCase Ending("A rule ends the block its last instruction ends", []
        {
            guest::Machine machine = LoadCode(Return);
            machine.AddTranslationRule(std::make_shared<TestRule>(Text + 5, 1, [](translate::RuleEmitter& emitter)
            {
                emitter.GetAssembler().mov(emitter.GetHostRegister(ZYDIS_REGISTER_EAX), 9);
                emitter.ReturnFromFunction(0);
                return true;
            }));
            BJIT_CHECK(EAXOf(Run(machine)) == 9);
        });
    }
}
