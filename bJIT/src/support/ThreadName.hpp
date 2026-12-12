#pragma once

#include <string_view>

namespace bjit
{
    /// Names the calling thread for debuggers and profilers.
    ///
    /// @param name The name. Some systems keep only its first 15 characters.
    void NameThisThread(std::string_view name) noexcept;
}
