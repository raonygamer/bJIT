#pragma once

#include <bjit/Export.hpp>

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
        // Exits linked to the blocks they reach. Frequent until the guest's code is warm.
        Linking = 1u << 3,
        // Where a block differs from its reference; see CoherenceReference.
        Coherence = 1u << 4,
        // What each stage of the lowering made of a block, its lines starting with the
        // stage's name; see ExecutionMode::Lowered.
        Lowering = 1u << 5,
        // Where a block's code differs from its comparison's; see BlockComparison. Each
        // line starts "warning: " or "notice: ".
        Comparison = 1u << 6,
    };

    using LogCategories = std::uint32_t;

    inline constexpr LogCategories AllLogCategories = 0x7F;

    constexpr LogCategories operator|(LogCategory a, LogCategory b) noexcept
    {
        return static_cast<LogCategories>(a) | static_cast<LogCategories>(b);
    }

    // Whether this build of bJIT has its log: without the BJIT_LOGGING build option, which
    // only debug builds have by default, Recompiler::setLog sends nothing.
    BJIT_API bool logBuilt() noexcept;

    // Receives a line at a time, without a line end, on the thread whose work it tells of,
    // which may be any guest thread: it must be thread-safe.
    using LogSink = std::function<void(LogCategory category, std::string_view line)>;
}
