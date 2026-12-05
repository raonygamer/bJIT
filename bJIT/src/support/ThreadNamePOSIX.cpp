#include "support/ThreadName.hpp"

#include <algorithm>
#include <array>
#include <pthread.h>

namespace bjit
{
    void nameThisThread(std::string_view name) noexcept
    {
        // pthread_setname_np takes at most 15 characters and the terminator.
        std::array<char, 16> text = {};
        std::copy_n(name.begin(), std::min(name.size(), text.size() - 1), text.begin());
        pthread_setname_np(pthread_self(), text.data());
    }
}
