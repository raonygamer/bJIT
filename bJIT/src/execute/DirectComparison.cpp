#include "execute/DirectComparison.hpp"

#include "execute/Dispatcher.hpp"

#include <bjit/Log.hpp>

#include <cstdint>

namespace bjit
{
    namespace
    {
        // A block's host code, from where indirect branches enter it.
        std::size_t sizeOf(const TranslatedBlock& block) noexcept
        {
            return block.HostSize + (block.HostStart - block.IndirectStart);
        }

        Address lastOf(const TranslatedBlock& block) noexcept
        {
            return block.Instructions.empty() ? block.Entry : block.Instructions.back().second;
        }
    }

    void compareWithDirect(const ExecutionEnvironment& environment, const TranslatedBlock& lowered)
    {
        const Log& log = environment.Diagnostics;
        TranslationOptions options;
        options.Bypass = lowered.Bypass;
        auto translated = environment.BlockTranslator.translate(lowered.Entry, options);
        if (!translated || !*translated)
        {
            log.print(LogCategory::Comparison, "warning: 0x{:08X}: direct: {}", lowered.Entry, translated ? "no block" : translated.error().Message);
            return;
        }
        const TranslatedBlock& direct = **translated;
        const std::size_t loweredSize = sizeOf(lowered);
        const std::size_t directSize = sizeOf(direct);
        if (lowered.Instructions.size() != direct.Instructions.size() || lastOf(lowered) != lastOf(direct))
        {
            log.print(LogCategory::Comparison, "warning: 0x{:08X}: lowered {} instructions to 0x{:08X}, direct {} to 0x{:08X}", lowered.Entry, lowered.Instructions.size(), lastOf(lowered), direct.Instructions.size(), lastOf(direct));
        }
        else if (loweredSize != directSize)
        {
            const auto change = (static_cast<std::int64_t>(loweredSize) - static_cast<std::int64_t>(directSize)) * 100 / static_cast<std::int64_t>(directSize);
            log.print(LogCategory::Comparison, "{}: 0x{:08X}: {} instructions, lowered {} B, direct {} B, {:+}%", loweredSize > directSize ? "warning" : "notice", lowered.Entry, lowered.Instructions.size(), loweredSize, directSize, change);
        }
        environment.BlockTranslator.discard(direct.HostStart);
    }
}
