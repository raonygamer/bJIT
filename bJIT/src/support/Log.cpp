#include "support/Log.hpp"

namespace bjit
{
    bool LogBuilt() noexcept
    {
        return BJIT_LOGGING != 0;
    }

    void Log::Set(LogSink output, LogCategories wanted)
    {
        const bool present = static_cast<bool>(output);
        std::shared_ptr<const LogSink> next = present ? std::make_shared<const LogSink>(std::move(output)) : nullptr;
        {
            std::scoped_lock lock(sinkMutex);
            sink.swap(next);
        }
        categories.store(present ? wanted : 0, std::memory_order_relaxed);
    }

    void Log::Write(LogCategory category, std::string_view line) const
    {
        std::shared_ptr<const LogSink> output;
        {
            std::scoped_lock lock(sinkMutex);
            output = sink;
        }
        if (output)
        {
            (*output)(category, line);
        }
    }
}
