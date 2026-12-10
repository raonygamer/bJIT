#pragma once

#include "translate/amd64/BlockBuilder.hpp"

#include <bjit/TranslationRule.hpp>

namespace bjit::amd64translation
{
    // What a rule translates with: the block's builder, at the instructions it took.
    class RuleEmitter final : public TranslationEmitter
    {
    public:
        RuleEmitter(BlockBuilder& builder, const TranslationContext& context) noexcept :
            m_Builder(builder),
            m_Context(context)
        {
        }

        std::span<const DecodedInstruction> block() const noexcept override
        {
            return m_Context.block();
        }

        std::uint32_t index() const noexcept override
        {
            return m_Context.index();
        }

        bool based() const noexcept override
        {
            return m_Context.based();
        }

        bool flagsLiveAfter(std::uint32_t count) const override
        {
            return m_Context.flagsLiveAfter(count);
        }

        Backend backend() const noexcept override
        {
            return Backend::amd64;
        }

        BackendAssembler assembler() noexcept override
        {
            return &m_Builder.assembler();
        }

        x86::Gp hostRegister(ZydisRegister reg) const override;

        std::optional<x86::Mem> memory(const ZydisDecodedOperand& operand) override
        {
            return m_Builder.memoryOf(operand);
        }

        bool markWritten(const ZydisDecodedOperand& memory) override
        {
            return m_Builder.markWritten(memory);
        }

        x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) override
        {
            return m_Builder.constant(bytes, alignment);
        }

        void jumpTo(Address address) override
        {
            m_Builder.linkableExit(address);
            m_Ended = true;
        }

        void returnFromFunction(std::uint16_t release) override
        {
            m_Builder.returnFrom(release);
            m_Ended = true;
        }

        bool ended() const noexcept
        {
            return m_Ended;
        }

    private:
        BlockBuilder& m_Builder;
        const TranslationContext& m_Context;
        bool m_Ended = false;
    };
}
