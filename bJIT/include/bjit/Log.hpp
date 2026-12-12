#pragma once

#include <bjit/Export.hpp>

#include <cstdint>
#include <functional>
#include <string_view>

namespace bjit
{
    /// What bJIT tells of its work, each a bit of a LogCategories mask.
    enum class LogCategory : std::uint32_t
    {
        /// Blocks translated, and where their host code went.
        Translation = 1u << 0,
        /// What Magnum did to them; see <bjit/Magnum.hpp>.
        Optimization = 1u << 1,
        /// Translations dropped, for a binding, a watch or an unloaded section.
        Invalidation = 1u << 2,
        /// Exits linked to the blocks they reach. Frequent until the guest's code is warm.
        Linking = 1u << 3,
        /// Instruction hooks reached with the guest's x87 in use, which host code then must
        /// leave alone: once per hook's address and thread. Reading the x87 costs each hook
        /// while it is on.
        Hooks = 1u << 4,
    };

    /// A set of LogCategory bits.
    using LogCategories = std::uint32_t;

    /// Every LogCategory.
    inline constexpr LogCategories AllLogCategories = 0x1F;

    /// Combines two categories into a mask.
    ///
    /// @param a One category.
    /// @param b The other.
    /// @return The mask with both.
    constexpr LogCategories operator|(LogCategory a, LogCategory b) noexcept
    {
        return static_cast<LogCategories>(a) | static_cast<LogCategories>(b);
    }

    /// Whether this build of bJIT has its log.
    ///
    /// @return False without the BJIT_LOGGING build option, which only debug builds have by
    /// default: guest::Machine::SetLog then sends nothing.
    BJIT_API bool LogBuilt() noexcept;

    /// Receives a line at a time, without a line end, on the thread whose work it tells of.
    ///
    /// @note It is called from any guest thread, and must be thread-safe.
    using LogSink = std::function<void(LogCategory category, std::string_view line)>;
}
