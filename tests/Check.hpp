#pragma once

#include <functional>
#include <source_location>
#include <string_view>

namespace bjit::tests
{
    // Records a failed expectation; the test run fails when any were recorded.
    void check(bool condition, std::string_view expression, std::source_location location = std::source_location::current());

    // Registers a test case to run from main.
    struct TestCase
    {
        TestCase(std::string_view name, std::function<void()> body);
    };

    // Registers a test case of translations themselves, host code and what is told of it,
    // which main skips where title code is interpreted.
    struct TranslationTestCase
    {
        TranslationTestCase(std::string_view name, std::function<void()> body);
    };
}

#define BJIT_CHECK(condition) ::bjit::tests::check(static_cast<bool>(condition), #condition)
