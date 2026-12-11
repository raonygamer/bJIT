#include "CorpusReplay.hpp"

#include "BothWays.hpp"

#include "bil/Verifier.hpp"
#include "execute/CapturedBlock.hpp"
#include "execute/ThreadContext.hpp"
#include "lower/amd64/Form.hpp"

#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace bjit::tests
{
    namespace
    {
        constexpr std::uint64_t PageSize = 0x1000;
        // What a reservation is rounded to on the hosts whose granularity is the largest.
        constexpr std::uint64_t RegionSize = 0x10000;
        constexpr std::string_view Extension = ".block";

        // The guest memory the blocks of a corpus are given, in one guest: pages stay
        // where a block had them, for the blocks after it.
        class ReplayedMemory
        {
        public:
            // The pages of the block's captured memory, in address order, each reserved
            // and committed; nothing where one cannot be.
            std::optional<std::vector<Address>> place(const CapturedBlock& block)
            {
                std::set<Address> pages;
                for (const CapturedBlock::Bytes& bytes : block.Memory)
                {
                    const std::uint64_t end = std::uint64_t{ bytes.At } + bytes.Data.size();
                    for (std::uint64_t page = bytes.At & ~(PageSize - 1); page < end; page += PageSize)
                    {
                        pages.insert(static_cast<Address>(page));
                    }
                }
                for (const Address page : pages)
                {
                    const auto region = static_cast<Address>(page & ~(RegionSize - 1));
                    if (!m_Regions.contains(region))
                    {
                        if (!m_Recompiler.reserveGuestMemoryAt(region, static_cast<std::uint32_t>(RegionSize)))
                        {
                            return std::nullopt;
                        }
                        m_Regions.insert(region);
                    }
                    if (!m_Pages.contains(page))
                    {
                        if (!m_Recompiler.commitGuestMemory(page, static_cast<std::uint32_t>(PageSize)) || !m_Recompiler.trackGuestWrites(page, static_cast<std::uint32_t>(PageSize)))
                        {
                            return std::nullopt;
                        }
                        m_Pages.insert(page);
                    }
                }
                return std::vector<Address>(pages.begin(), pages.end());
            }

            // Whether the page was marked as written since it was last asked.
            bool marked(Address page)
            {
                m_Written.clear();
                return m_Recompiler.takeGuestWrites(page, static_cast<std::uint32_t>(PageSize), m_Written) && !m_Written.empty();
            }

        private:
            Recompiler m_Recompiler;
            std::set<Address> m_Regions;
            std::set<Address> m_Pages;
            std::vector<AddressRange> m_Written;
        };

        // The pages' bytes as the block was captured with them: zero but for what it
        // captured.
        std::vector<std::byte> contentsOf(const CapturedBlock& block, const std::vector<Address>& pages)
        {
            std::vector<std::byte> contents(pages.size() * PageSize, std::byte{ 0 });
            for (const CapturedBlock::Bytes& bytes : block.Memory)
            {
                for (std::size_t i = 0; i < bytes.Data.size(); i++)
                {
                    const std::uint64_t at = std::uint64_t{ bytes.At } + i;
                    const auto page = std::ranges::lower_bound(pages, static_cast<Address>(at & ~(PageSize - 1)));
                    contents[static_cast<std::size_t>(page - pages.begin()) * PageSize + (at & (PageSize - 1))] = bytes.Data[i];
                }
            }
            return contents;
        }
    }

    CorpusReplay replayCorpus(const std::filesystem::path& folder, std::string_view only)
    {
        CorpusReplay replay;
        std::vector<std::filesystem::path> files;
        std::error_code error;
        for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder, error))
        {
            const std::string name = entry.path().filename().string();
            if (name.ends_with(Extension) && (only.empty() || name.find(only) != std::string::npos))
            {
                files.push_back(entry.path());
            }
        }
        if (error)
        {
            replay.Lines.push_back(std::format("unreadable {}: {}", folder.string(), error.message()));
            return replay;
        }
        std::ranges::sort(files);
        replay.Blocks = files.size();

        ReplayedMemory memory;
        // Made once the guest's memory has a place: its stubs have the guest's base.
        std::optional<BothWays> both;
        for (const std::filesystem::path& file : files)
        {
            const std::string name = file.filename().string();
            const auto unusable = [&](std::string_view how, std::string_view why)
            {
                replay.Lines.push_back(std::format("{} {}: {}", how, name, why));
                replay.Unusable++;
            };
            const Result<CapturedBlock> block = readCapturedBlock(file);
            if (!block)
            {
                unusable("unreadable", block.error().Message);
                continue;
            }
            if (const Result<void> verified = bil::verify(block->Code); !verified)
            {
                unusable("unreadable", "its bIL does not hold: " + verified.error().Message);
                continue;
            }
            if (block->State.size() != sizeof(ThreadContext))
            {
                unusable("unreadable", std::format("its state is {} bytes, not a thread's {}", block->State.size(), sizeof(ThreadContext)));
                continue;
            }
            const std::optional<std::vector<Address>> pages = memory.place(*block);
            if (!pages)
            {
                unusable("unplaced", "its memory has no place in this guest");
                continue;
            }
            if (!both)
            {
                both.emplace();
            }
            const std::vector<std::byte> initial = contentsOf(*block, *pages);
            const auto restore = [&]
            {
                for (std::size_t i = 0; i < pages->size(); i++)
                {
                    std::memcpy(toPointer<void>((*pages)[i]), initial.data() + i * PageSize, PageSize);
                }
            };
            restore();
            // What a block before this one marked is not this one's.
            for (const Address page : *pages)
            {
                memory.marked(page);
            }
            both->observe([&]
            {
                // The pages' bytes, and which of them the way marked as written. Putting
                // the bytes back marks nothing.
                BothWays::Left left{ .Memory = std::vector<std::byte>(initial.size()), .Marked = {} };
                for (std::size_t i = 0; i < pages->size(); i++)
                {
                    std::memcpy(left.Memory.data() + i * PageSize, toPointer<const void>((*pages)[i]), PageSize);
                }
                for (const Address page : *pages)
                {
                    left.Marked.push_back(memory.marked(page));
                }
                restore();
                return left;
            });
            ThreadContext start{};
            std::memcpy(static_cast<void*>(&start), block->State.data(), sizeof(ThreadContext));
            // The generic form alone is what the host's forms stand on: both agree.
            static constexpr lower::FormTable GenericOnly{};
            std::optional<std::string> difference = both->difference(block->Code, start, lower::amd64::forms());
            if (!difference)
            {
                difference = both->difference(block->Code, start, GenericOnly);
                if (difference)
                {
                    difference = "by the generic form alone: " + *difference;
                }
            }
            if (difference)
            {
                replay.Lines.push_back(std::format("differs {}: {}", name, *difference));
                replay.Differing++;
            }
        }
        return replay;
    }
}
