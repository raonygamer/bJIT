#include <bjit/tests/Suite.hpp>

#include "Check.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Memory.hpp>

#include <cstdio>
#include <print>
#include <string>
#include <vector>

namespace bjit::tests
{
    namespace
    {
        /// A test case registered to run.
        struct Registered
        {
            std::string Name;           ///< What the test case shows, printed with its result.
            std::function<void()> Body; ///< Runs the test case.
        };

        /// Gives the test cases registered, made on first use so that registrations in other
        /// files' static initializers find it whatever their order.
        ///
        /// @return The test cases, in the order registered.
        std::vector<Registered>& GetRegistry()
        {
            static std::vector<Registered> Registry;
            return Registry;
        }

        /// The failed expectations recorded so far, in all test cases.
        int Failures = 0;
    }

    void Check(bool condition, std::string_view expression, std::source_location location)
    {
        if (!condition)
        {
            Failures++;
            std::println(stderr, "{}:{}: check failed: {}", location.file_name(), location.line(), expression);
        }
    }

    TestCase::TestCase(std::string_view name, std::function<void()> body)
    {
        GetRegistry().push_back({ std::string(name), std::move(body) });
    }
}

int bjit::tests::Run(int argc, char** argv)
{
    std::string_view only;
    for (int i = 1; i < argc; i++)
    {
        const std::string_view argument = argv[i];
        if (argument.starts_with("--only="))
        {
            only = argument.substr(7);
        }
        else if (argument == "--based")
        {
            if (auto set = bjit::guest::SetAddressing(bjit::guest::Addressing::Based); !set)
            {
                std::println(stderr, "cannot use based addressing: {}", set.error().Message);
                return 1;
            }
        }
        else if (argument == "--magnum")
        {
            bjit::magnum::SetMode(bjit::magnum::Mode::AtTranslation);
        }
        else
        {
            std::println(stderr, "unknown option {}", argument);
            return 2;
        }
    }
    bool matched = false;
    for (const auto& test : bjit::tests::GetRegistry())
    {
        if (!only.empty() && std::string_view(test.Name).find(only) == std::string_view::npos)
        {
            continue;
        }
        matched = true;
        const int before = bjit::tests::Failures;
        std::print("{} ... ", test.Name);
        std::fflush(stdout);
        test.Body();
        std::println("{}", bjit::tests::Failures == before ? "pass" : "FAIL");
    }
    if (!matched)
    {
        std::println(stderr, "No matching tests for {}", only);
        return 2;
    }
    return bjit::tests::Failures == 0 ? 0 : 1;
}
