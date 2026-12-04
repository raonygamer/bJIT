#pragma once

#include <bjit/Export.hpp>

#include <memory>
#include <string_view>

namespace bjit
{
    BJIT_API std::string_view version() noexcept;

    // Owns the guest instruction decoder and the executable memory of translated code.
    class Recompiler
    {
    public:
        BJIT_API Recompiler();
        BJIT_API ~Recompiler();
        BJIT_API Recompiler(Recompiler&&) noexcept;
        BJIT_API Recompiler& operator=(Recompiler&&) noexcept;
        Recompiler(const Recompiler&) = delete;
        Recompiler& operator=(const Recompiler&) = delete;

    private:
        struct State;
        std::unique_ptr<State> m_State;
    };
}
