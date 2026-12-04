#include "translate/CodeCache.hpp"

#include <algorithm>
#include <mutex>

namespace bjit
{
    const TranslatedBlock* CodeCache::find(Address entry) const
    {
        return m_Index.find(entry);
    }

    std::pair<const TranslatedBlock&, bool> CodeCache::insert(TranslatedBlock block)
    {
        std::unique_lock lock(m_Mutex);
        if (const auto it = m_Blocks.find(block.Entry); it != m_Blocks.end())
        {
            return { *it->second, false };
        }
        auto owned = std::make_unique<TranslatedBlock>(std::move(block));
        const TranslatedBlock& stored = *owned;
        m_ByHostAddress[stored.HostStart] = &stored;
        m_Blocks[stored.Entry] = std::move(owned);
        m_Index.insert(stored);
        m_LowestHost.store(std::min(m_LowestHost.load(std::memory_order_relaxed), stored.HostStart), std::memory_order_release);
        m_HighestHost.store(std::max(m_HighestHost.load(std::memory_order_relaxed), stored.HostStart + stored.HostSize), std::memory_order_release);
        return { stored, true };
    }

    std::optional<Address> CodeCache::titleAddressAt(std::uintptr_t pc) const
    {
        if (pc < m_LowestHost.load(std::memory_order_acquire) || pc >= m_HighestHost.load(std::memory_order_acquire))
        {
            return std::nullopt;
        }
        std::shared_lock lock(m_Mutex);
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

    std::vector<const TranslatedBlock*> CodeCache::invalidate(Address begin, Address end)
    {
        std::vector<const TranslatedBlock*> removed;
        std::unique_lock lock(m_Mutex);
        for (auto it = m_Blocks.begin(); it != m_Blocks.end();)
        {
            const auto& instructions = it->second->Instructions;
            const bool overlaps = std::any_of(instructions.begin(), instructions.end(), [&](const auto& instruction)
            {
                return instruction.second >= begin && instruction.second < end;
            });
            if (overlaps)
            {
                m_Index.erase(it->first);
                removed.push_back(it->second.get());
                m_Retired.push_back(std::move(it->second));
                it = m_Blocks.erase(it);
            }
            else
            {
                ++it;
            }
        }
        return removed;
    }
}
