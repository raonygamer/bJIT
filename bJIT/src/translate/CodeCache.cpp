#include "translate/CodeCache.hpp"

#include <algorithm>

namespace bjit
{
    const TranslatedBlock* CodeCache::find(Address entry) const noexcept
    {
        const auto it = m_Blocks.find(entry);
        return it == m_Blocks.end() ? nullptr : it->second.get();
    }

    const TranslatedBlock& CodeCache::insert(TranslatedBlock block)
    {
        auto owned = std::make_unique<TranslatedBlock>(std::move(block));
        const TranslatedBlock& stored = *owned;
        m_ByHostAddress[stored.HostStart] = &stored;
        m_Blocks[stored.Entry] = std::move(owned);
        return stored;
    }

    std::optional<Address> CodeCache::titleAddressAt(std::uintptr_t pc) const noexcept
    {
        auto it = m_ByHostAddress.upper_bound(pc);
        if (it == m_ByHostAddress.begin())
        {
            return std::nullopt;
        }
        const TranslatedBlock& block = *(--it)->second;
        if (pc - block.HostStart >= block.HostSize || block.Instructions.empty())
        {
            return std::nullopt;
        }
        const auto offset = static_cast<std::uint32_t>(pc - block.HostStart);
        auto instruction = std::upper_bound(block.Instructions.begin(), block.Instructions.end(), offset, [](std::uint32_t value, const auto& entry)
        {
            return value < entry.first;
        });
        if (instruction == block.Instructions.begin())
        {
            return std::nullopt;
        }
        return std::prev(instruction)->second;
    }
}
