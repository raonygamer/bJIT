#include "execute/TranslationWorkers.hpp"

#include "execute/Dispatcher.hpp"
#include "support/ThreadName.hpp"

#include <bjit/Magnum.hpp>

#include <algorithm>
#include <atomic>
#include <format>

namespace bjit::execute
{
    Result<std::optional<PendingBlock>> AssembleBlock(const Environment& environment, guest::Address address, bool bypass, bool ahead)
    {
        translate::Options options;
        options.Bypass = bypass;
        options.Ahead = ahead;
        magnum::Optimizer* optimizer = environment.Optimizer;
        switch (magnum::GetMode())
        {
        case magnum::Mode::AtTranslation:
            options.Optimize = true;
            break;
        case magnum::Mode::InBackground:
            // The optimizer translates blocks again as plain ones.
            if (optimizer && !bypass && !environment.Bindings.Contains(address))
            {
                options.Counter = optimizer->GetCounter();
            }
            break;
        case magnum::Mode::Off:
            break;
        }
        const std::uint64_t generation = environment.Cache.GetGeneration();
        Result<std::optional<translate::Assembled>> assembled = environment.BlockTranslator.Assemble(address, options);
        if (!assembled)
        {
            return std::unexpected(std::move(assembled.error()));
        }
        if (!*assembled)
        {
            return std::nullopt;
        }
        return PendingBlock{ .Block = std::move(**assembled), .Generation = generation };
    }

    Result<const translate::Block*> PlaceBlock(const Environment& environment, PendingBlock pending)
    {
        const guest::Address address = pending.Block.Translation.Entry;
        const std::uint64_t generation = pending.Generation;
        // Code invalidated since it was assembled may be gone, or hooked: not worth placing.
        if (environment.Cache.GetGeneration() != generation)
        {
            environment.Diagnostics.print(LogCategory::Translation, "Translate 0x{:08X}: discarded, code was invalidated while it was translated", address);
            return nullptr;
        }
        Result<translate::Block> placed = environment.BlockTranslator.Place(std::move(pending.Block));
        if (!placed)
        {
            return std::unexpected(std::move(placed.error()));
        }
        const std::uintptr_t hostStart = placed->HostStart;
        const auto [cached, inserted] = environment.Cache.Insert(std::move(*placed), environment.Watches, generation);
        if (!inserted)
        {
            environment.BlockTranslator.Discard(hostStart);
        }
        if (!cached)
        {
            environment.Diagnostics.print(LogCategory::Translation, "Translate 0x{:08X}: discarded, code was invalidated while it was translated", address);
            return nullptr;
        }
        if (!inserted)
        {
            environment.Diagnostics.print(LogCategory::Translation, "Translate 0x{:08X}: duplicate discarded, another thread translated it first", address);
        }
        else if (cached->CounterSlot && environment.Optimizer)
        {
            environment.Optimizer->Track(*cached);
        }
        return cached;
    }

    Result<const translate::Block*> TranslateBlock(const Environment& environment, guest::Address address, bool bypass)
    {
        for (;;)
        {
            Result<std::optional<PendingBlock>> pending = AssembleBlock(environment, address, bypass, false);
            if (!pending)
            {
                return std::unexpected(std::move(pending.error()));
            }
            if (!*pending)
            {
                return nullptr;
            }
            Result<const translate::Block*> cached = PlaceBlock(environment, std::move(**pending));
            if (!cached || *cached)
            {
                return cached;
            }
            // Stale: another thread may have translated it again meanwhile.
            if (const translate::Block* found = bypass ? environment.Cache.FindBypass(address) : environment.Cache.Find(address))
            {
                return found;
            }
        }
    }

    TranslationWorkers::TranslationWorkers(const Environment& environment, std::uint32_t count) :
        sharedEnvironment(environment)
    {
        threads.reserve(count);
        for (std::uint32_t index = 0; index < count; index++)
        {
            threads.emplace_back([this, index]
            {
                nameThisThread(std::format("bJIT translate {}", index));
                Work();
            });
        }
    }

    TranslationWorkers::~TranslationWorkers()
    {
        {
            std::scoped_lock lock(mutex);
            stopping = true;
        }
        queued.notify_all();
        threads.clear();
    }

    Result<const translate::Block*> TranslationWorkers::GetBlockAt(guest::Address address)
    {
        std::unique_lock lock(mutex);
        translated.wait(lock, [&]
        {
            return !inFlight.contains(address);
        });
        if (const translate::Block* cached = sharedEnvironment.Cache.Find(address))
        {
            return cached;
        }
        if (const auto found = ready.find(address); found != ready.end())
        {
            PendingBlock pending = std::move(found->second);
            ready.erase(found);
            std::erase(readyOrder, address);
            lock.unlock();
            Result<const translate::Block*> placed = PlaceBlock(sharedEnvironment, std::move(pending));
            if (!placed || *placed)
            {
                return placed;
            }
            lock.lock();
        }
        inFlight.insert(address);
        lock.unlock();
        Result<const translate::Block*> block = TranslateBlock(sharedEnvironment, address, false);
        lock.lock();
        inFlight.erase(address);
        translated.notify_all();
        return block;
    }

    void TranslationWorkers::Reached(const translate::Block& block)
    {
        // Each later time, only this flag is read, from the block the dispatcher just used:
        // the cache's index is not looked up on the guest's path again.
        std::atomic_ref<bool> queuedOnce(block.SuccessorsQueued);
        if (queuedOnce.load(std::memory_order_relaxed) || queuedOnce.exchange(true, std::memory_order_relaxed))
        {
            return;
        }
        // Most often, all are cached already: then the lock is not taken.
        if (std::ranges::all_of(block.Successors, [&](guest::Address successor)
        {
            return sharedEnvironment.Cache.Find(successor) != nullptr;
        }))
        {
            return;
        }
        {
            std::scoped_lock lock(mutex);
            Queue(block.Successors, 0);
        }
        queued.notify_all();
    }

    bool TranslationWorkers::IsTaken(guest::Address address) const
    {
        return inFlight.contains(address) || ready.contains(address) || sharedEnvironment.Cache.Find(address) != nullptr;
    }

    void TranslationWorkers::Work()
    {
        std::unique_lock lock(mutex);
        for (;;)
        {
            queued.wait(lock, [&]
            {
                return stopping || std::ranges::any_of(waiting, [](const std::deque<guest::Address>& addresses)
                {
                    return !addresses.empty();
                });
            });
            if (stopping)
            {
                return;
            }
            const auto shallowest = std::ranges::find_if(waiting, [](const std::deque<guest::Address>& addresses)
            {
                return !addresses.empty();
            });
            const std::uint32_t depth = static_cast<std::uint32_t>(shallowest - waiting.begin());
            const guest::Address address = shallowest->back();
            shallowest->pop_back();
            if (IsTaken(address))
            {
                continue;
            }
            inFlight.insert(address);
            lock.unlock();
            // A failed translation is left for the guest, which reports it if it gets there.
            Result<std::optional<PendingBlock>> pending = AssembleBlock(sharedEnvironment, address, false, true);
            lock.lock();
            inFlight.erase(address);
            if (pending && *pending)
            {
                if (depth + 1 < MaxDepth)
                {
                    Queue((*pending)->Block.Translation.Successors, depth + 1);
                }
                if (ready.size() == MaxReady)
                {
                    ready.erase(readyOrder.front());
                    readyOrder.pop_front();
                }
                ready.emplace(address, std::move(**pending));
                readyOrder.push_back(address);
            }
            translated.notify_all();
        }
    }

    void TranslationWorkers::Queue(const std::vector<guest::Address>& successors, std::uint32_t depth)
    {
        std::deque<guest::Address>& addresses = waiting[depth];
        for (const guest::Address successor : successors)
        {
            if (IsTaken(successor))
            {
                continue;
            }
            if (addresses.size() == MaxQueued)
            {
                addresses.pop_front();
            }
            addresses.push_back(successor);
        }
    }
}
