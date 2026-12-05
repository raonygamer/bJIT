#include "support/ThreadName.hpp"

#include <string>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit
{
    void nameThisThread(std::string_view name) noexcept
    {
        const std::wstring text(name.begin(), name.end());
        SetThreadDescription(GetCurrentThread(), text.c_str());
    }
}
