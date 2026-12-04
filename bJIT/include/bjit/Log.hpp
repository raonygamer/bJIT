#pragma once

#include <cstdint>
#include <functional>
#include <string_view>

namespace bjit
{
    // What bJIT tells of its work, each a bit of a LogCategories mask.
    enum class LogCategory : std::uint32_t
    {
        // Blocks translated, and where their host code went.
        Translation = 1u << 0,
        // What Magnum did to them; see <bjit/Magnum.hpp>.
        Optimization = 1u << 1,
        // Translations dropped, for a binding, a watch or an unloaded section.
        Invalidation = 1u << 2,
        // Exits linked to the blocks they reach. Frequent until the title's code is warm.
        Linking = 1u << 3,
    };

    using LogCategories = std::uint32_t;

    inline constexpr LogCategories AllLogCategories = 0xF;

    constexpr LogCategories operator|(LogCategory a, LogCategory b) noexcept
    {
        return static_cast<LogCategories>(a) | static_cast<LogCategories>(b);
    }

    // Receives a line at a time, without a line end, on the thread whose work it tells of,
    // which may be any title thread: it must be thread-safe.
    using LogSink = std::function<void(LogCategory category, std::string_view line)>;
}
