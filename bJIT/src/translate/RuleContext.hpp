#pragma once

#include "translate/Translator.hpp"

#include <bjit/TranslationRule.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace bjit
{
    // What a rule is asked about: the block, as the translator decoded it.
    class RuleContext final : public TranslationContext
    {
    public:
        RuleContext(std::span<const DecodedInstruction> block, std::uint32_t index, bool based, const translate::Translator& translator) noexcept :
            m_Block(block),
            m_Index(index),
            m_Based(based),
            m_Translator(translator)
        {
        }

        std::span<const DecodedInstruction> block() const noexcept override
        {
            return m_Block;
        }

        std::uint32_t index() const noexcept override
        {
            return m_Index;
        }

        bool based() const noexcept override
        {
            return m_Based;
        }

        bool flagsLiveAfter(std::uint32_t count) const override
        {
            const std::size_t after = std::min<std::size_t>(std::size_t{ m_Index } + count, m_Block.size());
            return m_Translator.AreFlagsLiveAtEntry(m_Block.subspan(after));
        }

    private:
        std::span<const DecodedInstruction> m_Block;
        std::uint32_t m_Index;
        bool m_Based;
        const translate::Translator& m_Translator;
    };
}
