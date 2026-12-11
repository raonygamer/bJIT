#include "translate/CodeCache.hpp"

#include "translate/WatchTable.hpp"

#include <algorithm>
#include <mutex>

namespace bjit
{
    namespace
    {
        // The longest x86 instruction, in bytes.
        constexpr std::uint64_t MaxInstructionLength = 15;

        const char* partName(CodePart part) noexcept
        {
            switch (part)
            {
            case CodePart::WriteMarks:
                return ".marks";
            case CodePart::IndirectLookup:
                return ".lookup";
            case CodePart::ReturnCheck:
                return ".return";
            case CodePart::Rule:
                return ".rule";
            }
            return "";
        }
    }

    const TranslatedBlock* CodeCache::find(Address entry, std::uint8_t depth) const
    {
        if (depth == 0)
        {
            return m_Index.find(entry);
        }
        std::shared_lock lock(m_Mutex);
        const auto it = m_Blocks.find(keyOf(entry, false, depth));
        return it != m_Blocks.end() ? it->second.get() : nullptr;
    }

    const TranslatedBlock* CodeCache::findBypass(Address entry) const
    {
        return m_BypassIndex.find(entry);
    }

    std::pair<const TranslatedBlock&, bool> CodeCache::insert(TranslatedBlock block, const WatchTable& watches)
    {
        std::unique_lock lock(m_Mutex);
        if (const auto it = m_Blocks.find(keyOf(block)); it != m_Blocks.end())
        {
            return { *it->second, false };
        }
        auto owned = std::make_unique<TranslatedBlock>(std::move(block));
        const TranslatedBlock& stored = *owned;
        m_Blocks[keyOf(stored)] = std::move(owned);
        publish(stored, watches);
        if (auto* index = indexOf(stored))
        {
            index->insert(stored);
        }
        return { stored, true };
    }

    const TranslatedBlock* CodeCache::replace(const TranslatedBlock& old, TranslatedBlock block, const WatchTable& watches)
    {
        std::unique_lock lock(m_Mutex);
        const auto it = m_Blocks.find(keyOf(old));
        if (it == m_Blocks.end() || it->second.get() != &old || keyOf(block) != keyOf(old))
        {
            return nullptr;
        }
        auto owned = std::make_unique<TranslatedBlock>(std::move(block));
        const TranslatedBlock& stored = *owned;
        // The old block stays known by its host code, for faults in threads still in it.
        m_Retired.push_back(std::exchange(it->second, std::move(owned)));
        publish(stored, watches);
        if (auto* index = indexOf(stored))
        {
            index->replace(stored);
        }
        return &stored;
    }

    void CodeCache::publish(const TranslatedBlock& stored, const WatchTable& watches)
    {
        // An interpreted block has no host code to find, describe or watch.
        if (stored.HostSize == 0)
        {
            return;
        }
        m_ByHostAddress[stored.HostStart] = &stored;
        // Another thread translating the same entry waits on the lock, so none runs the
        // block before its hooks are in.
        for (const auto& [offset, address] : stored.PatchPoints)
        {
            watches.notify(address, reinterpret_cast<void*>(stored.HostStart + offset));
        }
        m_LowestHost.store(std::min(m_LowestHost.load(std::memory_order_relaxed), stored.HostStart), std::memory_order_release);
        m_HighestHost.store(std::max(m_HighestHost.load(std::memory_order_relaxed), stored.HostStart + stored.HostSize), std::memory_order_release);
        if (m_Map)
        {
            describe(stored);
        }
    }

    bool CodeCache::describeTo(const std::filesystem::path& path)
    {
        std::unique_lock lock(m_Mutex);
        m_Map.reset(std::fopen(path.string().c_str(), "w"));
        m_Describing.store(m_Map != nullptr, std::memory_order_relaxed);
        return m_Map != nullptr;
    }

    void CodeCache::describe(std::string_view name, std::uintptr_t start, std::size_t size)
    {
        std::unique_lock lock(m_Mutex);
        if (m_Map && size != 0)
        {
            std::fprintf(m_Map.get(), "%zx %zx %.*s\n", static_cast<std::size_t>(start), size, static_cast<int>(name.size()), name.data());
            std::fflush(m_Map.get());
        }
    }

    void CodeCache::describe(const TranslatedBlock& block)
    {
        const auto line = [&](std::uint32_t start, std::uint32_t end, Address address, const char* part)
        {
            if (end > start)
            {
                std::fprintf(m_Map.get(), "%zx %x guest_%08x%s\n", static_cast<std::size_t>(block.HostStart + start), end - start, address, part);
            }
        };
        if (block.IndirectStart != 0)
        {
            std::fprintf(m_Map.get(), "%zx %zx guest_%08x.indirect\n", static_cast<std::size_t>(block.IndirectStart), static_cast<std::size_t>(block.HostStart - block.IndirectStart), block.Entry);
        }
        // Each instruction's code runs to the next one's; the last one's takes the block's
        // exit too. The spans within it are named apart.
        auto span = block.Spans.begin();
        for (std::size_t i = 0; i < block.Instructions.size(); i++)
        {
            const auto [offset, address] = block.Instructions[i];
            const auto end = static_cast<std::uint32_t>(i + 1 < block.Instructions.size() ? block.Instructions[i + 1].first : block.HostSize);
            std::uint32_t at = offset;
            for (; span != block.Spans.end() && span->Start < end; ++span)
            {
                line(at, span->Start, address, "");
                line(span->Start, span->End, address, partName(span->Part));
                at = span->End;
            }
            line(at, end, address, "");
        }
        // Read while the guest still runs.
        std::fflush(m_Map.get());
    }

    std::optional<Address> CodeCache::guestAddressAt(std::uintptr_t pc) const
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

    std::optional<FaultSite> CodeCache::faultSiteAt(std::uintptr_t pc) const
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
        if (pc - block.HostStart >= block.HostSize)
        {
            return std::nullopt;
        }
        const auto offset = static_cast<std::uint32_t>(pc - block.HostStart);
        auto instruction = std::upper_bound(block.Instructions.begin(), block.Instructions.end(), offset, [](std::uint32_t value, const auto& entry)
        {
            return value < entry.first;
        });
        const bool found = instruction != block.Instructions.begin();
        if (!block.Lowered)
        {
            return found ? std::optional(FaultSite{ .Instruction = std::prev(instruction)->second, .How = FaultSite::Resume::ExitStub, .Landing = 0 }) : std::nullopt;
        }
        FaultSite site{ .Instruction = found ? std::prev(instruction)->second : block.Entry, .How = FaultSite::Resume::Nowhere, .Landing = 0 };
        auto access = std::upper_bound(block.Accesses.begin(), block.Accesses.end(), offset, [](std::uint32_t value, const GuardedAccess& entry)
        {
            return value < entry.Start;
        });
        if (found && access != block.Accesses.begin() && offset < std::prev(access)->End)
        {
            const std::uint32_t landing = std::prev(access)->Landing;
            if (isExitLanding(landing))
            {
                site.How = exitLandingStatus(landing) ? FaultSite::Resume::ExitStatus : FaultSite::Resume::Exit;
                site.Depth = exitLandingDepth(landing);
                return site;
            }
            site.How = FaultSite::Resume::Landing;
            site.Landing = block.HostStart + landing;
            return site;
        }
        auto probe = std::upper_bound(block.Probes.begin(), block.Probes.end(), offset, [](std::uint32_t value, const StackProbe& entry)
        {
            return value < entry.Start;
        });
        if (probe != block.Probes.begin() && offset < std::prev(probe)->End)
        {
            site.How = FaultSite::Resume::Unwind;
            site.Below = std::prev(probe)->Below;
        }
        return site;
    }

    std::vector<const TranslatedBlock*> CodeCache::invalidate(Address begin, Address end)
    {
        std::vector<const TranslatedBlock*> removed;
        std::unique_lock lock(m_Mutex);
        for (auto it = m_Blocks.begin(); it != m_Blocks.end();)
        {
            // Each instruction's bytes run to the next one's; the last one's, at most as long
            // as an instruction can be.
            const auto& instructions = it->second->Instructions;
            bool overlaps = false;
            for (std::size_t i = 0; i < instructions.size() && !overlaps; i++)
            {
                const std::uint64_t first = instructions[i].second;
                const std::uint64_t last = i + 1 < instructions.size() ? instructions[i + 1].second : first + MaxInstructionLength;
                overlaps = first < end && last > begin;
            }
            const auto [decidedFirst, decidedEnd] = it->second->Decided;
            overlaps = overlaps || (decidedFirst < end && decidedEnd > begin);
            if (overlaps)
            {
                if (auto* index = indexOf(*it->second))
                {
                    index->erase(it->second->Entry);
                }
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
