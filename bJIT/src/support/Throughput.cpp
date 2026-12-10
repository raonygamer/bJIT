#include "support/Throughput.hpp"

#include "support/Log.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>
#include <vector>

namespace bjit
{
    namespace
    {
        using Clock = Throughput::Clock;

        constexpr std::array<std::string_view, TranslationStageCount> StageNameTable = { "decode", "lift", "magnum", "prepare", "residence", "expand", "cover", "schedule", "settle", "floatcontrol", "placement", "stacking", "verify", "encode", "reencode", "place" };

        // How often the log has a line, at most.
        constexpr auto ReportPeriod = std::chrono::seconds(1);

        // A thread's counts, on a cache line of their own. Only the thread writes them, so
        // each is a load and a store, not a locked addition; others read them.
        struct alignas(64) Counters
        {
            std::atomic<std::uint64_t> Blocks{ 0 };
            std::atomic<std::uint64_t> GuestBytes{ 0 };
            std::atomic<std::uint64_t> Nanoseconds{ 0 };
            std::array<std::atomic<std::uint64_t>, TranslationStageCount> StageNanoseconds{};
        };

        void bump(std::atomic<std::uint64_t>& counter, std::uint64_t by) noexcept
        {
            counter.store(counter.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
        }

        void addTo(TranslationThroughput& into, const Counters& counters) noexcept
        {
            into.Blocks += counters.Blocks.load(std::memory_order_relaxed);
            into.GuestBytes += counters.GuestBytes.load(std::memory_order_relaxed);
            into.Nanoseconds += counters.Nanoseconds.load(std::memory_order_relaxed);
            for (std::size_t stage = 0; stage < TranslationStageCount; stage++)
            {
                into.StageNanoseconds[stage] += counters.StageNanoseconds[stage].load(std::memory_order_relaxed);
            }
        }

        // The threads' counters, those of threads that ended, and what the log told last.
        struct Registry
        {
            std::mutex Mutex;
            std::vector<const Counters*> Live;
            TranslationThroughput Ended;
            TranslationThroughput Reported;

            TranslationThroughput sum() const noexcept
            {
                TranslationThroughput total = Ended;
                for (const Counters* counters : Live)
                {
                    addTo(total, *counters);
                }
                return total;
            }
        };

        // Never destroyed: threads may end after static destruction began, and their
        // counters still go here.
        Registry& registry()
        {
            static Registry* const s_Registry = new Registry;
            return *s_Registry;
        }

        // The calling thread's counters, in the registry while it lives.
        class ThreadCounters
        {
        public:
            ThreadCounters()
            {
                Registry& counted = registry();
                const std::scoped_lock lock(counted.Mutex);
                counted.Live.push_back(&m_Counters);
            }

            ThreadCounters(const ThreadCounters&) = delete;
            ThreadCounters& operator=(const ThreadCounters&) = delete;

            ~ThreadCounters()
            {
                Registry& counted = registry();
                const std::scoped_lock lock(counted.Mutex);
                addTo(counted.Ended, m_Counters);
                std::erase(counted.Live, &m_Counters);
            }

            Counters& counters() noexcept
            {
                return m_Counters;
            }

        private:
            Counters m_Counters;
        };

        Counters& local()
        {
            thread_local ThreadCounters s_Counters;
            return s_Counters.counters();
        }

        std::uint64_t nanosecondsOf(Clock::duration elapsed) noexcept
        {
            return static_cast<std::uint64_t>(std::max<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(), 0));
        }

        // When the log has its next line, in the clock's nanoseconds; zero before the first
        // block, which starts the first period.
        std::atomic<std::int64_t> s_NextReport{ 0 };

        void report(const Log& log)
        {
            TranslationThroughput since;
            {
                Registry& counted = registry();
                const std::scoped_lock lock(counted.Mutex);
                const TranslationThroughput total = counted.sum();
                since.Blocks = total.Blocks - counted.Reported.Blocks;
                since.GuestBytes = total.GuestBytes - counted.Reported.GuestBytes;
                since.Nanoseconds = total.Nanoseconds - counted.Reported.Nanoseconds;
                for (std::size_t stage = 0; stage < TranslationStageCount; stage++)
                {
                    since.StageNanoseconds[stage] = total.StageNanoseconds[stage] - counted.Reported.StageNanoseconds[stage];
                }
                counted.Reported = total;
            }
            if (since.Blocks == 0 || since.Nanoseconds == 0)
            {
                return;
            }
            const double whole = static_cast<double>(since.Nanoseconds);
            std::string line = std::format("{} blocks, {:.1f} KB in {:.1f} ms, {:.0f} blocks/s;", since.Blocks, static_cast<double>(since.GuestBytes) / 1024.0, whole / 1e6, static_cast<double>(since.Blocks) * 1e9 / whole);
            std::uint64_t staged = 0;
            for (std::size_t stage = 0; stage < TranslationStageCount; stage++)
            {
                staged += since.StageNanoseconds[stage];
                const double share = static_cast<double>(since.StageNanoseconds[stage]) * 100.0 / whole;
                if (share >= 0.5)
                {
                    line += std::format(" {} {:.0f}%,", StageNameTable[stage], share);
                }
            }
            const std::uint64_t rest = since.Nanoseconds > staged ? since.Nanoseconds - staged : 0;
            line += std::format(" other {:.0f}%", static_cast<double>(rest) * 100.0 / whole);
            log.write(LogCategory::Throughput, line);
        }
    }

    std::string_view translationStageName(TranslationStage stage) noexcept
    {
        const auto index = static_cast<std::size_t>(stage);
        return index < StageNameTable.size() ? StageNameTable[index] : std::string_view();
    }

    TranslationThroughput translationThroughput()
    {
        return Throughput::total();
    }

    Throughput::Stages::Stages(TranslationStage first) noexcept :
        m_Stage(first),
        m_Started(Clock::now())
    {
    }

    Throughput::Stages::~Stages()
    {
        stop();
    }

    void Throughput::Stages::next(TranslationStage stage) noexcept
    {
        const Clock::time_point now = Clock::now();
        if (m_Running)
        {
            bump(local().StageNanoseconds[static_cast<std::size_t>(m_Stage)], nanosecondsOf(now - m_Started));
        }
        m_Stage = stage;
        m_Started = now;
        m_Running = true;
    }

    void Throughput::Stages::stop() noexcept
    {
        if (!m_Running)
        {
            return;
        }
        bump(local().StageNanoseconds[static_cast<std::size_t>(m_Stage)], nanosecondsOf(Clock::now() - m_Started));
        m_Running = false;
    }

    void Throughput::finish(Clock::time_point started, std::size_t guestBytes, const Log& log) noexcept
    {
        const Clock::time_point now = Clock::now();
        Counters& counters = local();
        bump(counters.Blocks, 1);
        bump(counters.GuestBytes, guestBytes);
        bump(counters.Nanoseconds, nanosecondsOf(now - started));
        if (!log.enabled(LogCategory::Throughput))
        {
            return;
        }
        const std::int64_t at = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        const std::int64_t period = std::chrono::duration_cast<std::chrono::nanoseconds>(ReportPeriod).count();
        std::int64_t next = s_NextReport.load(std::memory_order_relaxed);
        if (at < next || !s_NextReport.compare_exchange_strong(next, at + period, std::memory_order_relaxed))
        {
            return;
        }
        // The first block starts the first period, which the next line tells of whole.
        if (next == 0)
        {
            return;
        }
        try
        {
            report(log);
        }
        catch (...)
        {
            // Formatting failed for want of memory: this period goes untold.
        }
    }

    TranslationThroughput Throughput::total()
    {
        Registry& counted = registry();
        const std::scoped_lock lock(counted.Mutex);
        return counted.sum();
    }
}
