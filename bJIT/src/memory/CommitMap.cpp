#include "memory/CommitMap.hpp"

#include <algorithm>

namespace bjit
{
    namespace
    {
        constexpr std::size_t WordBits = 64;

        // Appends range, merged into the last one where they touch.
        void append(std::vector<CommitMap::Range>& ranges, std::size_t offset, std::size_t size)
        {
            if (!ranges.empty() && ranges.back().Offset + ranges.back().Size == offset)
            {
                ranges.back().Size += size;
                return;
            }
            ranges.push_back({ .Offset = offset, .Size = size });
        }
    }

    CommitMap::CommitMap(std::size_t size, std::size_t hostPageSize) :
        m_HostPageSize(std::max(hostPageSize, GuestPageSize)),
        m_Pages(size / GuestPageSize),
        m_Committed((m_Pages + WordBits - 1) / WordBits)
    {
    }

    bool CommitMap::committed(std::size_t offset) const noexcept
    {
        const std::size_t page = offset / GuestPageSize;
        return page < m_Pages && (m_Committed[page / WordBits] >> (page % WordBits) & 1) != 0;
    }

    void CommitMap::set(std::size_t page, bool committed) noexcept
    {
        const std::uint64_t bit = std::uint64_t{ 1 } << (page % WordBits);
        if (committed)
        {
            m_Committed[page / WordBits] |= bit;
        }
        else
        {
            m_Committed[page / WordBits] &= ~bit;
        }
    }

    bool CommitMap::hostPageCommitted(std::size_t offset) const noexcept
    {
        const std::size_t start = offset / m_HostPageSize * m_HostPageSize;
        for (std::size_t at = start; at < start + m_HostPageSize; at += GuestPageSize)
        {
            if (committed(at))
            {
                return true;
            }
        }
        return false;
    }

    std::vector<CommitMap::Range> CommitMap::hostPagesToCommit(std::size_t offset, std::size_t size) const
    {
        std::vector<Range> pages;
        const std::size_t end = offset + size;
        for (std::size_t at = offset / m_HostPageSize * m_HostPageSize; at < end; at += m_HostPageSize)
        {
            if (!hostPageCommitted(at))
            {
                append(pages, at, m_HostPageSize);
            }
        }
        return pages;
    }

    void CommitMap::markCommitted(std::size_t offset, std::size_t size) noexcept
    {
        for (std::size_t at = offset; at < offset + size; at += GuestPageSize)
        {
            set(at / GuestPageSize, true);
        }
    }

    CommitMap::Decommit CommitMap::decommit(std::size_t offset, std::size_t size)
    {
        Decommit result;
        const std::size_t end = offset + size;
        for (std::size_t host = offset / m_HostPageSize * m_HostPageSize; host < end; host += m_HostPageSize)
        {
            // The guest pages of this host page that the range decommits and that were
            // committed: the rest of the range's already read as zeros.
            const std::size_t from = std::max(offset, host);
            const std::size_t to = std::min(end, host + m_HostPageSize);
            std::vector<Range> dropped;
            for (std::size_t at = from; at < to; at += GuestPageSize)
            {
                if (committed(at))
                {
                    set(at / GuestPageSize, false);
                    append(dropped, at, GuestPageSize);
                }
            }
            if (dropped.empty())
            {
                continue;
            }
            if (!hostPageCommitted(host))
            {
                append(result.HostPages, host, m_HostPageSize);
                continue;
            }
            for (const Range& range : dropped)
            {
                append(result.Cleared, range.Offset, range.Size);
            }
        }
        return result;
    }
}
