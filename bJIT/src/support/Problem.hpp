#pragma once

#include <optional>
#include <string>
#include <utility>

namespace bjit
{
    // A rule a check finds broken, if it finds one: a flag, which a check returns in a
    // register, and why, kept on the thread until the next one is found. A check that
    // finds none costs the flag alone; one that finds one says why at once, and what
    // reads it reads it before another check runs.
    class Problem
    {
    public:
        Problem(std::nullopt_t) noexcept
        {
        }

        Problem(std::string text) :
            m_Found(true)
        {
            reason() = std::move(text);
        }

        Problem(const char* text) :
            m_Found(true)
        {
            reason() = text;
        }

        explicit operator bool() const noexcept
        {
            return m_Found;
        }

        // Why, where one is found.
        std::string& operator*() const noexcept
        {
            return reason();
        }

    private:
        static std::string& reason() noexcept
        {
            thread_local std::string s_Reason;
            return s_Reason;
        }

        bool m_Found = false;
    };
}
