#pragma once

#include <bjit/Throughput.hpp>

#include <chrono>
#include <cstddef>

namespace bjit
{
    class Log;

    // The calling thread's counts of what it translates; see translationThroughput.
    class Throughput
    {
    public:
        using Clock = std::chrono::steady_clock;

        // Times stages one after another on the calling thread, from its construction: next
        // ends the stage timed and starts another at the same reading of the clock, stop
        // ends it, and so does the destructor. Stages timed by one never run within
        // another's, so that no time counts twice.
        class Stages
        {
        public:
            explicit Stages(TranslationStage first) noexcept;
            Stages(const Stages&) = delete;
            Stages& operator=(const Stages&) = delete;
            ~Stages();

            void next(TranslationStage stage) noexcept;
            void stop() noexcept;

        private:
            TranslationStage m_Stage;
            Clock::time_point m_Started;
            bool m_Running = true;
        };

        // A block translated since started, of guestBytes of the guest's instructions.
        // Where LogCategory::Throughput is on and a second passed since its last line, the
        // log has what was translated since.
        static void finish(Clock::time_point started, std::size_t guestBytes, const Log& log) noexcept;

        // What every thread counted.
        static TranslationThroughput total();
    };
}
