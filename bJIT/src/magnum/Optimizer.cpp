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
    Optimizer::Optimizer(const Translator& translator, CodeCache& cache, BlockLinker& links, const WatchTable& watches, const Log& log, const std::atomic<bool>& stopRequested) :
        m_Translator(translator),
        m_Cache(cache),
        m_Links(links),
        m_Watches(watches),
        m_Log(log),
        m_StopRequested(stopRequested)
    {
        EntryCounts::reset();
        m_Thread = std::jthread([this](std::stop_token stop)
        {
            nameThisThread("Magnum Thread");
            run(std::move(stop));
        });
    }

    Optimizer::~Optimizer()
    {
        m_Thread.request_stop();
        m_Wake.notify_all();
    }

    std::optional<EntryCounter> Optimizer::counter() noexcept
    {
        return EntryCounts::take();
    }

    void Optimizer::track(const TranslatedBlock& block)
    {
        std::scoped_lock lock(m_Mutex);
        m_Arrived.push_back(&block);
    }

    void Optimizer::run(std::stop_token stop)
    {
        std::vector<const TranslatedBlock*> hot;
        std::uint32_t scans = 0;
        for (;;)
        {
            {
                std::unique_lock lock(m_Mutex);
                if (m_Wake.wait_for(lock, stop, ScanInterval, []
                {
                    return false;
                }) ||
                    stop.stop_requested())
                {
                    return;
                }
                for (const TranslatedBlock* block : m_Arrived)
                {
                    m_Counting.push_back({ block, *block->CounterSlot });
                }
                m_Arrived.clear();
            }
            if (m_StopRequested.load(std::memory_order_relaxed))
            {
                continue;
            }
            // Hot blocks leave the scan, which reads only the counters, in the order their
            // slots were taken. Blocks threads no longer find, which were invalidated, leave
            // it when they turn hot, and on every PruneScans'th scan.
            hot.clear();
            const bool prune = ++scans % PruneScans == 0;
            std::erase_if(m_Counting, [&](const Counted& counted)
            {
                const TranslatedBlock* block = counted.Block;
                const std::uint32_t entries = EntryCounts::read(counted.Slot);
                if (entries < HotEntries)
                {
                    return prune && m_Cache.find(block->Entry) != block;
                }
                if (m_Cache.find(block->Entry) != block)
                {
                    return true;
                }
                m_Log.print(LogCategory::Optimization, "magnum queued 0x{:08X} for optimization · entered {} times", block->Entry, entries);
                hot.push_back(block);
                return true;
            });
            for (const TranslatedBlock* block : hot)
            {
                if (stop.stop_requested() || m_StopRequested.load(std::memory_order_relaxed))
                {
                    break;
                }
                optimize(*block);
            }
        }
    }

    void Optimizer::optimize(const TranslatedBlock& block)
    {
        auto translated = m_Translator.translate(block.Entry, { .Optimize = true, .Again = true, .Counter = std::nullopt });
        if (!translated || !*translated)
        {
            m_Log.print(LogCategory::Optimization, "magnum left 0x{:08X} as it was · it could not be translated again", block.Entry);
            return;
        }
        const std::uintptr_t hostStart = (*translated)->HostStart;
        if (!m_Cache.replace(block, std::move(**translated), m_Watches))
        {
            m_Translator.discard(hostStart);
            m_Log.print(LogCategory::Optimization, "magnum dropped its translation of 0x{:08X} · the block was invalidated meanwhile", block.Entry);
            return;
        }
        const std::array<const TranslatedBlock*, 1> replaced{ &block };
        m_Links.forget(replaced);
        countReoptimized();
    }
}
