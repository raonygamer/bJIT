#include "Check.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Magnum.hpp>
#include <bjit/Memory.hpp>

#include <cstdio>
#include <print>
#include <string>
#include <vector>

namespace bjit::tests
{
    namespace
    {
        struct Registered
        {
            std::string Name;
            std::function<void()> Body;
            bool TranslationOnly;
        };

        std::vector<Registered>& registry()
        {
            static std::vector<Registered> s_Registry;
            return s_Registry;
        }

        int s_Failures = 0;
    }

    void check(bool condition, std::string_view expression, std::source_location location)
    {
        if (!condition)
        {
            s_Failures++;
            std::println(stderr, "{}:{}: check failed: {}", location.file_name(), location.line(), expression);
        }
    }

    TestCase::TestCase(std::string_view name, std::function<void()> body)
    {
        registry().push_back({ std::string(name), std::move(body), false });
    }

    TranslationTestCase::TranslationTestCase(std::string_view name, std::function<void()> body)
    {
        registry().push_back({ std::string(name), std::move(body), true });
    }
}

// --based runs every test with based title addressing, --magnum with blocks optimized as
// they are translated, --interpreted with title code interpreted.
int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++)
    {
        const std::string_view argument = argv[i];
        if (argument == "--based")
        {
            if (auto set = bjit::setTitleAddressing(bjit::TitleAddressing::Based); !set)
            {
                std::println(stderr, "cannot use based addressing: {}", set.error().Message);
                return 1;
            }
        }
        else if (argument == "--magnum")
        {
            bjit::magnum::setMode(bjit::magnum::Mode::AtTranslation);
        }
        else if (argument == "--interpreted")
        {
            bjit::setExecutionMode(bjit::ExecutionMode::Interpreted);
        }
        else
        {
            std::println(stderr, "unknown option {}", argument);
            return 1;
        }
    }
    for (const auto& test : bjit::tests::registry())
    {
        if (test.TranslationOnly && bjit::executionMode() == bjit::ExecutionMode::Interpreted)
        {
            std::println("skip {}", test.Name);
            continue;
        }
        const int before = bjit::tests::s_Failures;
        test.Body();
        std::println("{} {}", bjit::tests::s_Failures == before ? "pass" : "FAIL", test.Name);
    }
    return bjit::tests::s_Failures == 0 ? 0 : 1;
}
