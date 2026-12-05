#pragma once

#include <string_view>

namespace bjit
{
    // Names the calling thread for debuggers and profilers. Some systems keep only the
    // first 15 characters.
    void nameThisThread(std::string_view name) noexcept;
}
