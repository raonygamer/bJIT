#pragma once

#include <bjit/Log.hpp>

#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

namespace bjit
{
    // Where bJIT's lines go. A category that is off costs one relaxed load: lines are only
    // formatted for categories that are on. Without BJIT_LOGGING, FrequentLogCategories'
    // lines and their formatting are built out.
    //
    // Thread-safe, also while guest threads write: a line being written when the sink
    // changes goes to the one before.
    class Log
    {
    public:
#if BJIT_LOGGING
        static constexpr LogCategories BuiltCategories = AllLogCategories;
#else
        static constexpr LogCategories BuiltCategories = AllLogCategories & ~FrequentLogCategories;
#endif

        void set(LogSink sink, LogCategories categories);

        bool enabled(LogCategory category) const noexcept
        {
            // A category built out is known so where the line is: it and its formatting go.
            const auto bit = static_cast<LogCategories>(category);
            return (BuiltCategories & bit) != 0 && (m_Categories.load(std::memory_order_relaxed) & bit) != 0;
        }

        void write(LogCategory category, std::string_view line) const;

        template <typename... Arguments>
        void print(LogCategory category, std::format_string<Arguments...> format, Arguments&&... arguments) const
        {
            if (enabled(category))
            {
                write(category, std::format(format, std::forward<Arguments>(arguments)...));
            }
        }

    private:
        // Guards m_Sink, which is copied out to write: std::atomic<std::shared_ptr> is not in
        // every standard library bJIT builds with.
        mutable std::mutex m_SinkMutex;
        std::shared_ptr<const LogSink> m_Sink;
        std::atomic<LogCategories> m_Categories = 0;
    };
}
