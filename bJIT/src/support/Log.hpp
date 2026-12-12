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
    /// Where bJIT's lines go. A category that is off costs one relaxed load: lines are only
    /// formatted for categories that are on. Without BJIT_LOGGING, nothing is.
    ///
    /// @note Thread-safe, also while guest threads write: a line being written when the sink
    /// changes goes to the one before.
    class Log
    {
    public:
        /// Sends lines of the categories wanted to a sink from now on.
        ///
        /// @param output Where lines go; empty to drop them all.
        /// @param wanted The categories to write; ignored without @p output.
        void Set(LogSink output, LogCategories wanted);

        /// @param category The category asked about.
        /// @return Whether lines of @p category are written; always false without BJIT_LOGGING.
        bool IsEnabled([[maybe_unused]] LogCategory category) const noexcept
        {
#if BJIT_LOGGING
            return (categories.load(std::memory_order_relaxed) & static_cast<LogCategories>(category)) != 0;
#else
            // Built out: every line and its formatting go with it.
            return false;
#endif
        }

        /// Sends one line to the sink, whatever its category.
        ///
        /// @param category The line's category, passed on to the sink.
        /// @param line The line, without a line break.
        void Write(LogCategory category, std::string_view line) const;

        /// Formats and writes a line where its category is on; otherwise formats nothing.
        ///
        /// @tparam Arguments The types of the values formatted.
        /// @param category The line's category.
        /// @param format The line's format.
        /// @param arguments The values formatted into it.
        template <typename... Arguments>
        void Print(LogCategory category, std::format_string<Arguments...> format, Arguments&&... arguments) const
        {
            if (IsEnabled(category))
            {
                Write(category, std::format(format, std::forward<Arguments>(arguments)...));
            }
        }

    private:
        /// Guards sink, which is copied out to write: std::atomic<std::shared_ptr> is not in
        /// every standard library bJIT builds with.
        mutable std::mutex sinkMutex;
        std::shared_ptr<const LogSink> sink;       ///< Where lines go, or null.
        std::atomic<LogCategories> categories = 0; ///< The categories written.
    };
}
