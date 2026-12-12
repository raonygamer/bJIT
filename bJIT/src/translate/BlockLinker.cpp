#include "translate/BlockLinker.hpp"

#include <algorithm>
#include <limits>

namespace bjit
{
    BlockLinker::BlockLinker(asmjit::JitAllocator& allocator, const CodeCache& cache, const std::atomic<bool>& stopRequested) :
        m_Allocator(allocator),
        m_Cache(cache),
        m_StopRequested(stopRequested),
        m_Table(std::make_unique<std::atomic<std::uint64_t>[]>(IndirectEntries))
    {
    }

    void BlockLinker::setMissTarget(std::uintptr_t missTarget)
    {
        m_MissTarget = missTarget;
        for (std::size_t i = 0; i < IndirectEntries; i++)
        {
            m_Table[i].store(missTarget, std::memory_order_relaxed);
        }
    }

    bool BlockLinker::link(std::uintptr_t jump, const TranslatedBlock& target)
    {
        std::scoped_lock lock(m_Mutex);
        // Neither a stopping guest nor an invalidated block gets new links: unlinkAll and
        // forget run under the same lock, after the stop or the invalidation.
        if (m_StopRequested.load() || m_Cache.find(target.Entry) != &target)
        {
            return false;
        }
        // Unlinked, as a jump that leaves for the dispatcher leads only there.
        const std::uintptr_t unlinked = destinationOf(jump);
        // Another thread that left through the same jump linked it first. A jump leads to
        // one block only: links to another are cleared when it is forgotten.
        if (unlinked == target.HostStart)
        {
            return true;
        }
        if (!patch(jump, target.HostStart))
        {
            return false;
        }
        m_Incoming[target.HostStart].push_back({ jump, unlinked });
        return true;
    }

    void BlockLinker::remember(const TranslatedBlock& block) noexcept
    {
        std::atomic<std::uint64_t>& entry = m_Table[indexOf(block.Entry)];
        if (entry.load(std::memory_order_relaxed) == block.IndirectStart)
        {
            return;
        }
        entry.store(block.IndirectStart, std::memory_order_relaxed);
        // A stop or an invalidation that the lookups below miss empties the entry after this
        // store; one they see takes the entry back here. The fences order the store before
        // the loads, as the stopping or invalidating thread's own fence orders its side.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (m_StopRequested.load(std::memory_order_relaxed) || m_Cache.find(block.Entry) != &block)
        {
            std::uint64_t expected = block.IndirectStart;
            entry.compare_exchange_strong(expected, m_MissTarget, std::memory_order_relaxed);
        }
    }

    void BlockLinker::unlinkAll()
    {
        std::scoped_lock lock(m_Mutex);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const auto& [destination, jumps] : m_Incoming)
        {
            for (const Link& link : jumps)
            {
                clear(link);
            }
        }
        m_Incoming.clear();
        for (std::size_t i = 0; i < IndirectEntries; i++)
        {
            m_Table[i].store(m_MissTarget, std::memory_order_relaxed);
        }
    }

    void BlockLinker::forget(std::span<const TranslatedBlock* const> blocks)
    {
        std::scoped_lock lock(m_Mutex);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const TranslatedBlock* block : blocks)
        {
            if (const auto it = m_Incoming.find(block->HostStart); it != m_Incoming.end())
            {
                for (const Link& link : it->second)
                {
                    clear(link);
                }
                m_Incoming.erase(it);
            }
            std::uint64_t expected = block->IndirectStart;
            m_Table[indexOf(block->Entry)].compare_exchange_strong(expected, m_MissTarget, std::memory_order_relaxed);
            for (const ReturnCheck& check : block->ReturnChecks)
            {
                store(block->HostStart + check.Offset, static_cast<std::uint32_t>(check.Retired));
            }
        }
    }

    std::uintptr_t BlockLinker::destinationOf(std::uintptr_t jump) noexcept
    {
        const auto displacement = std::atomic_ref(*reinterpret_cast<std::int32_t*>(jump + 1)).load(std::memory_order_relaxed);
        return jump + JumpSize + static_cast<std::intptr_t>(displacement);
    }

    bool BlockLinker::patch(std::uintptr_t jump, std::uintptr_t destination)
    {
        const auto displacement = static_cast<std::int64_t>(destination) - static_cast<std::int64_t>(jump + JumpSize);
        if (displacement < std::numeric_limits<std::int32_t>::min() || displacement > std::numeric_limits<std::int32_t>::max())
        {
            return false;
        }
        return store(jump + 1, static_cast<std::uint32_t>(static_cast<std::int32_t>(displacement)));
    }

    template <typename Value>
    bool BlockLinker::store(std::uintptr_t code, Value value)
    {
        asmjit::JitAllocator::Span span;
        if (m_Allocator.query(asmjit::Out(span), reinterpret_cast<void*>(code)) != asmjit::Error::kOk)
        {
            return false;
        }
        // Written through the allocator's writable view, which is the executable one unless
        // the allocator maps code twice.
        auto* writable = static_cast<std::uint8_t*>(span.rw()) + (code - reinterpret_cast<std::uintptr_t>(span.rx()));
        std::atomic_ref(*reinterpret_cast<Value*>(writable)).store(value, std::memory_order_release);
        return true;
    }
}
