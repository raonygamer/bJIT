#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Recompiler.hpp>
#include <bjit/TranslationRule.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

// Translation rules in their bIL form, which runs wherever guest code is lifted: lowered
// blocks have it in their bIL, and the interpreter interprets it. The direct translator
// takes only a rule's amd64 form, so a rule of bIL alone leaves its instructions as they
// are there.
//
// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        // A rule of only a bIL form, of count instructions at address.
        class IRRule final : public TranslationRule
        {
        public:
            using Body = std::function<void(IREmitter&)>;

            IRRule(Address address, std::uint32_t count, Body body) :
                m_Address(address),
                m_Count(count),
                m_Body(std::move(body))
            {
            }

            std::string_view name() const noexcept override
            {
                return "test";
            }

            std::uint32_t match(const TranslationContext& context) const override
            {
                return context.instruction().Address == m_Address ? m_Count : 0;
            }

            bool translateIR(IREmitter& emitter, std::uint32_t) const override
            {
                m_Body(emitter);
                return true;
            }

        private:
            Address m_Address;
            std::uint32_t m_Count;
            Body m_Body;
        };

        Recompiler loadCode(std::span<const std::uint8_t> main)
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            std::ranges::copy(main, code.begin());
            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(code)).value()));
            return recompiler;
        }

        std::optional<StopInfo> run(Recompiler& recompiler)
        {
            auto stop = tests::run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        std::uint32_t eaxOf(const std::optional<StopInfo>& stop)
        {
            return stop ? stop->Registers.EAX : 0xDEADBEEF;
        }

        constexpr Address s_Text = SyntheticXBE::TextAddress;

        constexpr std::uint8_t s_Add[] = {
            0xB8, 0x05, 0x00, 0x00, 0x00,       // mov eax, 5
            0x83, 0xC0, 0x03,                   // add eax, 3 (ruled)
            0x89, 0xC3,                         // mov ebx, eax
            0xC3,                               // ret
        };

        const LiftedTestCase s_Registers("A rule's bIL reads and writes the guest's registers in place of its instructions", []
        {
            Recompiler recompiler = loadCode(s_Add);
            recompiler.addTranslationRule(std::make_shared<IRRule>(s_Text + 5, 1, [](IREmitter& emitter)
            {
                const IRValue eax = emitter.readRegister(ZYDIS_REGISTER_EAX);
                emitter.writeRegister(ZYDIS_REGISTER_EAX, emitter.binary(IROperation::Mul, eax, emitter.constant(IRType::I32, 10)));
            }));
            const auto stop = run(recompiler);
            BJIT_CHECK(eaxOf(stop) == 50);
            BJIT_CHECK(stop && stop->Registers.EBX == 50);
        });

        // 2.75 rounded by FISTP, to nearest, is 3.
        constexpr std::uint8_t s_Store[] = {
            0x68, 0x00, 0x00, 0x30, 0x40,       // push 2.75f
            0xD9, 0x04, 0x24,                   // fld dword [esp]
            0xDB, 0x1C, 0x24,                   // fistp dword [esp] (ruled)
            0x58,                               // pop eax
            0xD9, 0xE8,                         // fld1
            0x6A, 0x00,                         // push 0
            0xDB, 0x1C, 0x24,                   // fistp dword [esp]
            0x5B,                               // pop ebx
            0xC3,                               // ret
        };

        const LiftedTestCase s_X87("A rule's bIL pops the x87 stack and stores to its instruction's memory operand", []
        {
            Recompiler recompiler = loadCode(s_Store);
            recompiler.addTranslationRule(std::make_shared<IRRule>(s_Text + 8, 1, [](IREmitter& emitter)
            {
                // Truncated, as FISTTP does.
                const IRValue top = emitter.readX87(0);
                emitter.store(emitter.instruction().Operands[0], emitter.convert(IRConversion::FloatToInteger, IRType::I32, top));
                emitter.popX87(1);
            }));
            const auto stop = run(recompiler);
            BJIT_CHECK(eaxOf(stop) == 2);
            // The stack, popped, takes the next load at the same register.
            BJIT_CHECK(stop && stop->Registers.EBX == 1);
        });

        const TestCase s_Invalid("A rule whose bIL is of the wrong types leaves its instructions as they are", []
        {
            Recompiler recompiler = loadCode(s_Store);
            recompiler.addTranslationRule(std::make_shared<IRRule>(s_Text + 8, 1, [](IREmitter& emitter)
            {
                // An F64 to a doubleword.
                emitter.store(emitter.instruction().Operands[0], emitter.readX87(0));
                emitter.popX87(1);
            }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 3);
        });

        constexpr std::uint8_t s_Return[] = {
            0xB8, 0x07, 0x00, 0x00, 0x00,       // mov eax, 7
            0xC3,                               // ret (ruled)
        };

        const LiftedTestCase s_Ending("A rule's bIL ends the block its last instruction ends, or is not used", []
        {
            Recompiler recompiler = loadCode(s_Return);
            const TranslationRuleID returns = recompiler.addTranslationRule(std::make_shared<IRRule>(s_Text + 5, 1, [](IREmitter& emitter)
            {
                emitter.writeRegister(ZYDIS_REGISTER_EAX, emitter.constant(IRType::I32, 9));
                emitter.returnFromFunction(0);
            }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 9);

            BJIT_CHECK(recompiler.removeTranslationRule(returns));
            recompiler.addTranslationRule(std::make_shared<IRRule>(s_Text + 5, 1, [](IREmitter& emitter)
            {
                emitter.writeRegister(ZYDIS_REGISTER_EAX, emitter.constant(IRType::I32, 9));
            }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 7);
        });
    }
}
