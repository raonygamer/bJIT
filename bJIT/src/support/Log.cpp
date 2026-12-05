#include "support/Log.hpp"

namespace bjit
{
    bool logBuilt() noexcept
    {
        return BJIT_LOGGING != 0;
    }

    void Log::set(LogSink sink, LogCategories categories)
    {
        const bool present = static_cast<bool>(sink);
        m_Sink.store(present ? std::make_shared<const LogSink>(std::move(sink)) : nullptr, std::memory_order_release);
        m_Categories.store(present ? categories : 0, std::memory_order_relaxed);
    }

    void Log::write(LogCategory category, std::string_view line) const
    {
        if (const std::shared_ptr<const LogSink> sink = m_Sink.load(std::memory_order_acquire))
        {
            (*sink)(category, line);
        }
    }
}
