#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace bjit
{
    // Which of a reservation's guest pages are committed, and what committing or
    // decommitting some of them does to the host's pages, which may be larger: a host page
    // is committed while any of its guest pages is. Offsets and sizes are in bytes from the
    // reservation's start, in whole guest pages.
    //
    // Decommitted guest pages read as zeros when committed again, as the kernel's do. One
    // that shares its host page with committed ones cannot be given back, so it is cleared
    // instead: the guest pages of a committed host page that are not committed always hold
    // zeros, as they did when it was first committed.
    class CommitMap
    {
    public:
        // The pages guests commit, the Xbox's.
        static constexpr std::size_t GuestPageSize = 0x1000;

        // A range of bytes, from the reservation's start.
        struct Range
        {
            std::size_t Offset = 0;
            std::size_t Size = 0;
        };

        // What a decommit leaves to do: host pages to give back, and guest pages to clear,
        // each range of them merged where they touch.
        struct Decommit
        {
            std::vector<Range> HostPages;
            std::vector<Range> Cleared;
        };

        CommitMap() = default;
        // size and hostPageSize are multiples of GuestPageSize; a host page smaller than a
        // guest page counts as one.
        CommitMap(std::size_t size, std::size_t hostPageSize);

        // The host pages under [offset, offset + size) that are not committed yet: those to
        // commit before marking the guest pages with markCommitted.
        std::vector<Range> hostPagesToCommit(std::size_t offset, std::size_t size) const;
        void markCommitted(std::size_t offset, std::size_t size) noexcept;

        // Marks the guest pages of [offset, offset + size) decommitted, and says what that
        // does to the host's.
        Decommit decommit(std::size_t offset, std::size_t size);

        bool committed(std::size_t offset) const noexcept;

        std::size_t hostPageSize() const noexcept
        {
            return m_HostPageSize;
        }

    private:
        // Whether any guest page of the host page at offset is committed.
        bool hostPageCommitted(std::size_t offset) const noexcept;
        void set(std::size_t page, bool committed) noexcept;

        std::size_t m_HostPageSize = GuestPageSize;
        std::size_t m_Pages = 0;
        std::vector<std::uint64_t> m_Committed;
    };
}
