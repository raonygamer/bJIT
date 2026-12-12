#include "magnum/Optimizer.hpp"

#include "magnum/Counters.hpp"
#include "support/Log.hpp"
#include "support/ThreadName.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/CodeCache.hpp"
#include "translate/Translator.hpp"

#include <array>
#include <utility>

namespace bjit::magnum
{
    Optimizer::Optimizer(const translate::Translator& blockTranslator, translate::CodeCache& blockCache, translate::BlockLinker& blockLinker, const translate::WatchTable& watchTable, const Log& logSink, const std::atomic<bool>& stopFlag) :
        translator(blockTranslator),
        cache(blockCache),
        links(blockLinker),
        watches(watchTable),
        log(logSink),
        stopRequested(stopFlag)
    {
        EntryCounterTable::Reset();
        thread = std::jthread([this](std::stop_token stop)
        {
            nameThisThread("Magnum Thread");
            Run(std::move(stop));
        });
    }

    Optimizer::~Optimizer()
    {
        thread.request_stop();
        wake.notify_all();
    }

    std::optional<EntryCounter> Optimizer::GetCounter() noexcept
    {
        return EntryCounterTable::Take();
    }

    void Optimizer::Track(const translate::Block& block)
    {
        std::scoped_lock lock(mutex);
        arrived.push_back(&block);
    }

    void Optimizer::Run(std::stop_token stop)
    {
        std::vector<const translate::Block*> hot;
        std::uint32_t scans = 0;
        for (;;)
        {
            {
                std::unique_lock lock(mutex);
                if (wake.wait_for(lock, stop, ScanInterval, []
                {
                    return false;
                }) ||
                    stop.stop_requested())
                {
                    return;
                }
                for (const translate::Block* block : arrived)
                {
                    counting.push_back({ block, *block->CounterSlot });
                }
                arrived.clear();
            }
            if (stopRequested.load(std::memory_order_relaxed))
            {
                continue;
            }
            // Hot blocks leave the scan, which reads only the counters, in the order their
            // slots were taken. Blocks threads no longer find, which were invalidated, leave
            // it when they turn hot, and on every PruneScans'th scan.
            hot.clear();
            const bool prune = ++scans % PruneScans == 0;
            std::erase_if(counting, [&](const Counted& counted)
            {
                const translate::Block* block = counted.Block;
                const std::uint32_t entries = EntryCounterTable::Read(counted.Slot);
                if (entries < HotEntries)
                {
                    return prune && cache.Find(block->Entry) != block;
                }
                if (cache.Find(block->Entry) != block)
                {
                    return true;
                }
                log.print(LogCategory::Optimization, "Magnum background: queued 0x{:08X}, entries {}", block->Entry, entries);
                hot.push_back(block);
                return true;
            });
            for (const translate::Block* block : hot)
            {
                if (stop.stop_requested() || stopRequested.load(std::memory_order_relaxed))
                {
                    break;
                }
                Optimize(*block);
            }
        }
    }

    void Optimizer::Optimize(const translate::Block& block)
    {
        auto translated = translator.Translate(block.Entry, { .Optimize = true, .Again = true, .Counter = std::nullopt });
        if (!translated || !*translated)
        {
            log.print(LogCategory::Optimization, "Magnum background: kept 0x{:08X}, its retranslation failed", block.Entry);
            return;
        }
        const std::uintptr_t hostStart = (*translated)->HostStart;
        if (!cache.Replace(block, std::move(**translated), watches))
        {
            translator.Discard(hostStart);
            log.print(LogCategory::Optimization, "Magnum background: discarded 0x{:08X}, invalidated while it was retranslated", block.Entry);
            return;
        }
        const std::array<const translate::Block*, 1> replaced{ &block };
        links.Forget(replaced);
        CountReoptimized();
    }
}
