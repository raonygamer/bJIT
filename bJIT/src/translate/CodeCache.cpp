#include "translate/CodeCache.hpp"

#include "translate/WatchTable.hpp"

#include <algorithm>
#include <mutex>

namespace bjit::translate
{
    namespace
    {
        /// The longest x86 instruction, in bytes.
        constexpr std::uint64_t MaxInstructionLength = 15;

        /// @param part What a span of code does.
        /// @return The suffix that names it in the perf map, after `guest_<address>`.
        const char* GetPartName(CodePart part) noexcept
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

    const Block* CodeCache::Find(guest::Address entry) const
    {
        return index.Find(entry);
    }

    const Block* CodeCache::FindBypass(guest::Address entry) const
    {
        return bypassIndex.Find(entry);
    }

    std::vector<const Block*> CodeCache::GetActive() const
    {
        std::vector<const Block*> active;
        std::shared_lock lock(mutex);
        active.reserve(blocks.size());
        for (const auto& [key, block] : blocks)
        {
            active.push_back(block.get());
        }
        return active;
    }

    std::pair<const Block*, bool> CodeCache::Insert(Block block, const translate::WatchTable& watches, std::uint64_t translatedAt)
    {
        std::unique_lock lock(mutex);
        if (generation.load(std::memory_order_relaxed) != translatedAt)
        {
            return { nullptr, false };
        }
        if (const auto it = blocks.find(GetKey(block)); it != blocks.end())
        {
            return { it->second.get(), false };
        }
        auto owned = std::make_unique<Block>(std::move(block));
        const Block& stored = *owned;
        blocks[GetKey(stored)] = std::move(owned);
        Publish(stored, watches);
        GetIndex(stored).Insert(stored);
        return { &stored, true };
    }

    void CodeCache::Publish(const Block& stored, const translate::WatchTable& watches)
    {
        byHostAddress[stored.HostStart] = &stored;
        // Another thread translating the same entry waits on the lock, so none runs the
        // block before its hooks are in.
        for (const auto& [offset, address] : stored.PatchPoints)
        {
            watches.Notify(address, reinterpret_cast<void*>(stored.HostStart + offset));
        }
        lowestHost.store(std::min(lowestHost.load(std::memory_order_relaxed), stored.HostStart), std::memory_order_release);
        highestHost.store(std::max(highestHost.load(std::memory_order_relaxed), stored.HostStart + stored.HostSize), std::memory_order_release);
        if (map)
        {
            Describe(stored);
        }
    }

    bool CodeCache::DescribeTo(const std::filesystem::path& path)
    {
        std::unique_lock lock(mutex);
        map.reset(std::fopen(path.string().c_str(), "w"));
        describing.store(map != nullptr, std::memory_order_relaxed);
        return map != nullptr;
    }

    void CodeCache::Describe(std::string_view name, std::uintptr_t start, std::size_t size)
    {
        std::unique_lock lock(mutex);
        if (map && size != 0)
        {
            std::fprintf(map.get(), "%zx %zx %.*s\n", static_cast<std::size_t>(start), size, static_cast<int>(name.size()), name.data());
            std::fflush(map.get());
        }
    }

    void CodeCache::Describe(const Block& block)
    {
        const auto line = [&](std::uint32_t start, std::uint32_t end, guest::Address address, const char* part)
        {
            if (end > start)
            {
                std::fprintf(map.get(), "%zx %x guest_%08x%s\n", static_cast<std::size_t>(block.HostStart + start), end - start, address, part);
            }
        };
        if (block.IndirectStart != 0)
        {
            std::fprintf(map.get(), "%zx %zx guest_%08x.indirect\n", static_cast<std::size_t>(block.IndirectStart), static_cast<std::size_t>(block.HostStart - block.IndirectStart), block.Entry);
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
                line(span->Start, span->End, address, GetPartName(span->Part));
                at = span->End;
            }
            line(at, end, address, "");
        }
        // Read while the guest still runs.
        std::fflush(map.get());
    }

    std::optional<guest::Address> CodeCache::GetGuestAddressAt(std::uintptr_t pc) const
    {
        if (pc < lowestHost.load(std::memory_order_acquire) || pc >= highestHost.load(std::memory_order_acquire))
        {
            return std::nullopt;
        }
        std::shared_lock lock(mutex);
        auto it = byHostAddress.upper_bound(pc);
        if (it == byHostAddress.begin())
        {
            return std::nullopt;
        }
        const Block& block = *(--it)->second;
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

    std::vector<const Block*> CodeCache::Retire(std::span<const guest::Address> entries)
    {
        std::vector<const Block*> removed;
        if (entries.empty())
        {
            return removed;
        }
        std::unique_lock lock(mutex);
        generation.fetch_add(1, std::memory_order_release);
        for (const auto entry : entries)
        {
            for (const bool bypass : { false, true })
            {
                const auto* block = bypass ? FindBypass(entry) : Find(entry);
                if (block)
                {
                    GetIndex(*block).Erase(entry);
                    removed.push_back(block);
                    retired.push_back(std::move(blocks.extract(GetKey(*block)).mapped()));
                }
            }
        }
        return removed;
    }

    std::vector<const Block*> CodeCache::Invalidate(guest::Address begin, guest::Address end)
    {
        std::vector<const Block*> removed;
        std::unique_lock lock(mutex);
        generation.fetch_add(1, std::memory_order_release);
        for (auto it = blocks.begin(); it != blocks.end();)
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
#if defined(__aarch64__)
            for (const auto& [first, last] : it->second->Inlined)
                overlaps |= first < end && last > begin;
#endif
            if (overlaps)
            {
                GetIndex(*it->second).Erase(it->second->Entry);
                removed.push_back(it->second.get());
                retired.push_back(std::move(it->second));
                it = blocks.erase(it);
            }
            else
            {
                ++it;
            }
        }
        return removed;
    }

    std::vector<void*> CodeCache::GetPatchPoints(guest::Address address) const
    {
        std::vector<void*> points;
        std::shared_lock lock(mutex);
        for (const auto& [entry, block] : blocks)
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
