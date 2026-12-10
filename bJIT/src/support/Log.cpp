#include "support/Log.hpp"

namespace bjit
{
    LogCategories builtLogCategories() noexcept
    {
        return Log::BuiltCategories;
    }

    void Log::set(LogSink sink, LogCategories categories)
    {
        const bool present = static_cast<bool>(sink);
        std::shared_ptr<const LogSink> next = present ? std::make_shared<const LogSink>(std::move(sink)) : nullptr;
        {
            std::scoped_lock lock(m_SinkMutex);
            m_Sink.swap(next);
        }
        m_Categories.store(present ? categories : 0, std::memory_order_relaxed);
    }

    void Log::write(LogCategory category, std::string_view line) const
    {
        std::shared_ptr<const LogSink> sink;
        {
            std::scoped_lock lock(m_SinkMutex);
            sink = m_Sink;
        }
        if (sink)
        {
            (*sink)(category, line);
        }
    }
}
