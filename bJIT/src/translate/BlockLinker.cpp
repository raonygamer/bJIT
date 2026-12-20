#include "translate/BlockLinker.hpp"

#include <algorithm>
#include <limits>

namespace bjit::translate
{
    BlockLinker::BlockLinker(asmjit::JitAllocator& codeAllocator, const CodeCache& blockCache, const std::atomic<bool>& stopFlag) :
        allocator(codeAllocator),
        cache(blockCache),
        stopRequested(stopFlag),
        table(std::make_unique<std::atomic<std::uint64_t>[]>(IndirectEntries))
    {
    }

    std::vector<std::uint8_t> BlockLinker::CopyCode(const Block& block)
    {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(block.HostStart);
        std::vector<std::uint8_t> code(block.InstructionBytes);
        std::scoped_lock lock(mutex);
        std::copy_n(bytes, code.size(), code.begin());
        return code;
    }

    void BlockLinker::SetMissTarget(std::uintptr_t target)
    {
        missTarget = target;
        for (std::size_t i = 0; i < IndirectEntries; i++)
        {
            table[i].store(target, std::memory_order_relaxed);
        }
    }

    bool BlockLinker::Link(std::uintptr_t jump, const Block& target)
    {
        std::scoped_lock lock(mutex);
        // Neither a stopping guest nor an invalidated block gets new links: UnlinkAll and
        // Forget run under the same lock, after the stop or the invalidation.
        if (stopRequested.load() || cache.Find(target.Entry) != &target)
        {
            return false;
        }
        // Unlinked, as a jump that leaves for the dispatcher leads only there.
        const std::uintptr_t unlinked = GetDestination(jump);
        // Another thread that left through the same jump linked it first. A jump leads to
        // one block only: links to another are cleared when it is forgotten.
        if (unlinked == target.HostStart)
        {
            return true;
        }
        if (!Patch(jump, target.HostStart))
        {
            return false;
        }
        incoming[target.HostStart].push_back({ jump, unlinked });
        return true;
    }

    void BlockLinker::Remember(const Block& block) noexcept
    {
        std::atomic<std::uint64_t>& entry = table[GetIndex(block.Entry)];
        if (entry.load(std::memory_order_relaxed) == block.IndirectStart)
        {
            return;
        }
        entry.store(block.IndirectStart, std::memory_order_relaxed);
        // A stop or an invalidation that the lookups below miss empties the entry after this
        // store; one they see takes the entry back here. The fences order the store before
        // the loads, as the stopping or invalidating thread's own fence orders its side.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (stopRequested.load(std::memory_order_relaxed) || cache.Find(block.Entry) != &block)
        {
            std::uint64_t expected = block.IndirectStart;
            entry.compare_exchange_strong(expected, missTarget, std::memory_order_relaxed);
        }
    }

    void BlockLinker::UnlinkAll()
    {
        std::scoped_lock lock(mutex);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const auto& [destination, jumps] : incoming)
        {
            for (const IncomingJump& link : jumps)
            {
                Clear(link);
            }
        }
        incoming.clear();
        for (std::size_t i = 0; i < IndirectEntries; i++)
        {
            table[i].store(missTarget, std::memory_order_relaxed);
        }
    }

    void BlockLinker::Forget(std::span<const Block* const> blocks)
    {
        std::scoped_lock lock(mutex);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const Block* block : blocks)
        {
            if (const auto it = incoming.find(block->HostStart); it != incoming.end())
            {
                for (const IncomingJump& link : it->second)
                {
                    Clear(link);
                }
                incoming.erase(it);
            }
            std::uint64_t expected = block->IndirectStart;
            table[GetIndex(block->Entry)].compare_exchange_strong(expected, missTarget, std::memory_order_relaxed);
            for (const ReturnCheck& check : block->ReturnChecks)
            {
                Store(block->HostStart + check.Offset, static_cast<std::uint32_t>(check.Retired));
            }
        }
    }

#if defined(__aarch64__)
    // A64 jumps read an aligned literal. No live instructions are patched.
    std::uintptr_t BlockLinker::GetDestination(std::uintptr_t jump) noexcept
    {
        return std::atomic_ref(*reinterpret_cast<std::uintptr_t*>(jump)).load(std::memory_order_relaxed);
    }

    bool BlockLinker::Patch(std::uintptr_t jump, std::uintptr_t destination)
    {
        return Store(jump, destination);
    }
#else
    std::uintptr_t BlockLinker::GetDestination(std::uintptr_t jump) noexcept
    {
        const auto displacement = std::atomic_ref(*reinterpret_cast<std::int32_t*>(jump + 1)).load(std::memory_order_relaxed);
        return jump + JumpSize + static_cast<std::intptr_t>(displacement);
    }

    bool BlockLinker::Patch(std::uintptr_t jump, std::uintptr_t destination)
    {
        const auto displacement = static_cast<std::int64_t>(destination) - static_cast<std::int64_t>(jump + JumpSize);
        if (displacement < std::numeric_limits<std::int32_t>::min() || displacement > std::numeric_limits<std::int32_t>::max())
        {
            return false;
        }
        return Store(jump + 1, static_cast<std::uint32_t>(static_cast<std::int32_t>(displacement)));
    }
#endif

    template <typename Value>
    bool BlockLinker::Store(std::uintptr_t code, Value value)
    {
        asmjit::JitAllocator::Span span;
        if (allocator.query(asmjit::Out(span), reinterpret_cast<void*>(code)) != asmjit::Error::kOk)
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
