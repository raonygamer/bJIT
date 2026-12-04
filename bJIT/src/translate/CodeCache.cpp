#include "translate/CodeCache.hpp"

#include "translate/InstructionWatches.hpp"

#include <algorithm>
#include <mutex>

namespace bjit
{
    const TranslatedBlock* CodeCache::find(Address entry) const
    {
        return m_Index.find(entry);
    }

    std::pair<const TranslatedBlock&, bool> CodeCache::insert(TranslatedBlock block, const InstructionWatches& watches)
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
        // Another thread translating the same entry waits on the lock, so none runs the
        // block before its hooks are in.
        for (const auto& [offset, address] : stored.PatchPoints)
        {
            watches.notify(address, reinterpret_cast<void*>(stored.HostStart + offset));
        }
        m_Index.insert(stored);
        m_LowestHost.store(std::min(m_LowestHost.load(std::memory_order_relaxed), stored.HostStart), std::memory_order_release);
        m_HighestHost.store(std::max(m_HighestHost.load(std::memory_order_relaxed), stored.HostStart + stored.HostSize), std::memory_order_release);
        if (m_Map)
        {
            describe(stored);
        }
        return { stored, true };
    }

    bool CodeCache::describeTo(const std::filesystem::path& path)
    {
        std::unique_lock lock(m_Mutex);
        m_Map.reset(std::fopen(path.string().c_str(), "w"));
        return m_Map != nullptr;
    }

    void CodeCache::describe(const TranslatedBlock& block)
    {
        // Each instruction's code runs to the next one's; the last one's takes the block's
        // exit too.
        for (std::size_t i = 0; i < block.Instructions.size(); i++)
        {
            const auto [offset, address] = block.Instructions[i];
            const std::size_t end = i + 1 < block.Instructions.size() ? block.Instructions[i + 1].first : block.HostSize;
            std::fprintf(m_Map.get(), "%zx %zx title_%08x\n", static_cast<std::size_t>(block.HostStart + offset), end - offset, address);
        }
        // Read while the title still runs.
        std::fflush(m_Map.get());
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

    std::vector<void*> CodeCache::patchPointsOf(Address address) const
    {
        std::vector<void*> points;
        std::shared_lock lock(m_Mutex);
        for (const auto& [entry, block] : m_Blocks)
        {
            for (const auto& [offset, watched] : block->PatchPoints)
            {
                if (watched == address)
                {
                    points.push_back(reinterpret_cast<void*>(block->HostStart + offset));
                }
            }
        }
        return points;
    }
}
