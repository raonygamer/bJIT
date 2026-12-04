#include "translate/CodeCache.hpp"

#include <algorithm>
#include <mutex>

namespace bjit
{
    const TranslatedBlock* CodeCache::find(Address entry) const
    {
        std::shared_lock lock(m_Mutex);
        const auto it = m_Blocks.find(entry);
        return it == m_Blocks.end() ? nullptr : it->second.get();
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

    void CodeCache::invalidate(Address begin, Address end)
    {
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
                m_Retired.push_back(std::move(it->second));
                it = m_Blocks.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
}
