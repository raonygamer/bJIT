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

/// Runs the test cases registered and prints each one's result.
///
/// --based runs every test with based guest addressing, --magnum with blocks optimized as
/// they are translated. --only=<text> runs only the tests whose names contain text.
///
/// @param argc The count of arguments in @p argv.
/// @param argv The program's name, then the options.
/// @return 0 where every test passed, or 1 where one failed or an option is wrong.
int main(int argc, char** argv)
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
            return 1;
        }
    }
    for (const auto& test : bjit::tests::GetRegistry())
    {
        if (!only.empty() && std::string_view(test.Name).find(only) == std::string_view::npos)
        {
            continue;
        }
        const int before = bjit::tests::Failures;
        std::print("{} ... ", test.Name);
        std::fflush(stdout);
        test.Body();
        std::println("{}", bjit::tests::Failures == before ? "pass" : "FAIL");
    }
    return bjit::tests::Failures == 0 ? 0 : 1;
}
