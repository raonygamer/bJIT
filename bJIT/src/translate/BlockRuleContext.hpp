#pragma once

#include "translate/Translator.hpp"

#include <bjit/translate/Rule.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace bjit::translate
{
    /// What a rule is asked about: the block, as the translator decoded it.
    class BlockRuleContext final : public RuleContext
    {
    public:
        /// Makes the context of one instruction of a block.
        ///
        /// @param decodedBlock The block's instructions, which must outlive the context.
        /// @param ruleIndex The index of the instruction the rule is asked about.
        /// @param isBased Whether the guest's memory is based.
        /// @param owner The translator, which tells where the flags are live.
        BlockRuleContext(std::span<const DecodedInstruction> decodedBlock, std::uint32_t ruleIndex, bool isBased, const translate::Translator& owner) noexcept :
            block(decodedBlock),
            index(ruleIndex),
            based(isBased),
            translator(owner)
        {
        }

        /// @return The block's instructions.
        std::span<const DecodedInstruction> GetBlock() const noexcept override
        {
            return block;
        }

        /// @return The index of the instruction the rule is asked about.
        std::uint32_t GetIndex() const noexcept override
        {
            return index;
        }

        /// @return Whether the guest's memory is based.
        bool IsBased() const noexcept override
        {
            return based;
        }

        /// Asks the translator about the instructions of the block after those covered; a
        /// count past the block's end covers it all.
        ///
        /// @param count How many instructions, from the one asked about, the translation
        ///        covers.
        /// @return Whether the code after them may read the arithmetic flags before writing
        ///         them.
        bool AreFlagsLiveAfter(std::uint32_t count) const override
        {
            const std::size_t after = std::min<std::size_t>(std::size_t{ index } + count, block.size());
            return translator.AreFlagsLiveAtEntry(block.subspan(after));
        }

    private:
        std::span<const DecodedInstruction> block; ///< See GetBlock.
        std::uint32_t index;                       ///< See GetIndex.
        bool based;                                ///< See IsBased.
        const translate::Translator& translator;   ///< Tells where the flags are live.
    };
}
