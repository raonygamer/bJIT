#include "Check.hpp"
#include "SyntheticXBE.hpp"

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

// Translation rules: their x86-64 code in place of the instructions they take.
//
// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        // A rule of count instructions at address, translated by body.
        class TestRule final : public translate::Rule
        {
        public:
            using Body = std::function<bool(translate::RuleEmitter&)>;

            TestRule(guest::Address address, std::uint32_t count, Body body) :
                m_Address(address),
                m_Count(count),
                m_Body(std::move(body))
            {
            }

            std::string_view GetName() const noexcept override
            {
                return "test";
            }

            std::uint32_t Match(const translate::RuleContext& context) const override
            {
                return context.GetInstruction().Address == m_Address ? m_Count : 0;
            }

            bool Translate(translate::RuleEmitter& emitter, std::uint32_t) const override
            {
                return m_Body(emitter);
            }

        private:
            guest::Address m_Address;
            std::uint32_t m_Count;
            Body m_Body;
        };

        guest::Machine loadCode(std::span<const std::uint8_t> main)
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            std::ranges::copy(main, code.begin());
            guest::Machine recompiler;
            BJIT_CHECK(recompiler.LoadXBE(xbe::File::Parse(SyntheticXBE::build(code)).value()));
            return recompiler;
        }

        std::optional<guest::StopInfo> run(guest::Machine& recompiler)
        {
            auto stop = recompiler.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        std::uint32_t eaxOf(const std::optional<guest::StopInfo>& stop)
        {
            return stop ? stop->Registers.EAX : 0xDEADBEEF;
        }

        constexpr guest::Address s_Text = SyntheticXBE::TextAddress;

        constexpr std::uint8_t s_Add[] = {
            0xB8, 0x05, 0x00, 0x00, 0x00,       // mov eax, 5
            0x83, 0xC0, 0x03,                   // add eax, 3 (ruled)
            0x89, 0xC3,                         // mov ebx, eax
            0xC3,                               // ret
        };

        const TestCase s_Registers("A rule's code changes the guest's registers in place of its instructions", []
        {
            guest::Machine recompiler = loadCode(s_Add);
            recompiler.AddTranslationRule(std::make_shared<TestRule>(s_Text + 5, 1, [](translate::RuleEmitter& emitter)
            {
                const asmjit::x86::Gp eax = emitter.GetHostRegister(ZYDIS_REGISTER_EAX);
                emitter.GetAssembler().imul(eax, eax, 10);
                return true;
            }));
            const auto stop = run(recompiler);
            BJIT_CHECK(eaxOf(stop) == 50);
            BJIT_CHECK(stop && stop->Registers.EBX == 50);
        });

        const TestCase s_Declined("A rule that declines leaves its instructions as they are", []
        {
            guest::Machine recompiler = loadCode(s_Add);
            recompiler.AddTranslationRule(std::make_shared<TestRule>(s_Text + 5, 1, [](translate::RuleEmitter&)
            {
                return false;
            }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 8);
        });

        constexpr std::uint8_t s_Return[] = {
            0xB8, 0x07, 0x00, 0x00, 0x00,       // mov eax, 7
            0xC3,                               // ret (ruled)
        };

        const TestCase s_Ending("A rule ends the block its last instruction ends", []
        {
            guest::Machine recompiler = loadCode(s_Return);
            recompiler.AddTranslationRule(std::make_shared<TestRule>(s_Text + 5, 1, [](translate::RuleEmitter& emitter)
            {
                emitter.GetAssembler().mov(emitter.GetHostRegister(ZYDIS_REGISTER_EAX), 9);
                emitter.ReturnFromFunction(0);
                return true;
            }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 9);
        });
    }
}
