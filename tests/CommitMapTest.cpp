#include "Check.hpp"

#include "memory/CommitMap.hpp"

#include <cstddef>
#include <vector>

namespace bjit::tests
{
    namespace
    {
        using Ranges = std::vector<CommitMap::Range>;

        bool same(const Ranges& ranges, const Ranges& expected)
        {
            if (ranges.size() != expected.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < ranges.size(); i++)
            {
                if (ranges[i].Offset != expected[i].Offset || ranges[i].Size != expected[i].Size)
                {
                    return false;
                }
            }
            return true;
        }

        void commit(CommitMap& map, std::size_t offset, std::size_t size)
        {
            map.markCommitted(offset, size);
        }

        const TestCase s_SmallHostPages("Title pages on 4 KB host pages commit and decommit alone", []
        {
            CommitMap map(0x10000, 0x1000);
            BJIT_CHECK(same(map.hostPagesToCommit(0x1000, 0x3000), { { 0x1000, 0x3000 } }));
            commit(map, 0x1000, 0x3000);
            BJIT_CHECK(same(map.hostPagesToCommit(0, 0x6000), { { 0, 0x1000 }, { 0x4000, 0x2000 } }));
            const CommitMap::Decommit decommit = map.decommit(0x2000, 0x4000);
            BJIT_CHECK(same(decommit.HostPages, { { 0x2000, 0x2000 } }));
            BJIT_CHECK(decommit.Cleared.empty());
            BJIT_CHECK(map.committed(0x1000) && !map.committed(0x2000));
        });

        const TestCase s_LargeHostPages("Title pages on 16 KB host pages share them: committed with the first, cleared, given back with the last", []
        {
            CommitMap map(0x10000, 0x4000);
            // The first title page commits its host page; the rest of it comes along.
            BJIT_CHECK(same(map.hostPagesToCommit(0x1000, 0x1000), { { 0, 0x4000 } }));
            commit(map, 0x1000, 0x1000);
            BJIT_CHECK(same(map.hostPagesToCommit(0x2000, 0x3000), { { 0x4000, 0x4000 } }));
            commit(map, 0x2000, 0x3000);
            // Decommitted while its host page holds committed ones: cleared, kept.
            CommitMap::Decommit decommit = map.decommit(0x1000, 0x1000);
            BJIT_CHECK(decommit.HostPages.empty());
            BJIT_CHECK(same(decommit.Cleared, { { 0x1000, 0x1000 } }));
            // The last of a host page's: given back, not cleared.
            decommit = map.decommit(0x2000, 0x2000);
            BJIT_CHECK(same(decommit.HostPages, { { 0, 0x4000 } }));
            BJIT_CHECK(decommit.Cleared.empty());
            decommit = map.decommit(0x4000, 0x4000);
            BJIT_CHECK(same(decommit.HostPages, { { 0x4000, 0x4000 } }));
            // Pages not committed change nothing.
            decommit = map.decommit(0, 0x10000);
            BJIT_CHECK(decommit.HostPages.empty() && decommit.Cleared.empty());

            commit(map, 0, 0x10000);
            BJIT_CHECK(map.hostPagesToCommit(0, 0x10000).empty());
            decommit = map.decommit(0x3000, 0x6000);
            BJIT_CHECK(same(decommit.HostPages, { { 0x4000, 0x4000 } }));
            BJIT_CHECK(same(decommit.Cleared, { { 0x3000, 0x1000 }, { 0x8000, 0x1000 } }));
            BJIT_CHECK(map.committed(0x2000) && !map.committed(0x3000) && !map.committed(0x8000) && map.committed(0x9000));
            // A host page with committed title pages needs no commit for its others.
            BJIT_CHECK(same(map.hostPagesToCommit(0x3000, 0x6000), { { 0x4000, 0x4000 } }));
        });

        const TestCase s_HugeHostPages("Title pages on 64 KB host pages merge the host pages to give back", []
        {
            CommitMap map(0x40000, 0x10000);
            BJIT_CHECK(same(map.hostPagesToCommit(0xF000, 0x12000), { { 0, 0x30000 } }));
            commit(map, 0xF000, 0x12000);
            const CommitMap::Decommit decommit = map.decommit(0, 0x40000);
            BJIT_CHECK(same(decommit.HostPages, { { 0, 0x30000 } }));
            BJIT_CHECK(decommit.Cleared.empty());
        });
    }
}
