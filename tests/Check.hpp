#pragma once

#include <bjit/Recompiler.hpp>

#include <functional>
#include <source_location>
#include <string_view>

namespace bjit::tests
{
    // Records a failed expectation; the test run fails when any were recorded.
    void check(bool condition, std::string_view expression, std::source_location location = std::source_location::current());

    // Runs recompiler's guest as Recompiler::run does, and adds what it left to the test's
    // checksum: where and why it stopped, its registers, and its image's loaded sections.
    // --checksums prints each test's, so that modes can be compared.
    Result<StopInfo> run(Recompiler& recompiler);

    // Registers a test case to run from main.
    struct TestCase
    {
        TestCase(std::string_view name, std::function<void()> body);
    };

    // Registers a test case of translations themselves, host code and what is told of it,
    // which main skips where guest code is interpreted.
    struct TranslationTestCase
    {
        TranslationTestCase(std::string_view name, std::function<void()> body);
    };

    // Registers a test case of what the translator emits where it re-encodes the guest's
    // instructions: Magnum's rewrites, and the parts of that code. main skips it where
    // guest code is interpreted, or lowered from bIL.
    struct ReencodingTestCase
    {
        ReencodingTestCase(std::string_view name, std::function<void()> body);
    };

    // Registers a test case of what only bIL gives, such as a translation rule that has
    // no other form. main skips it where guest code is translated directly.
    struct LiftedTestCase
    {
        LiftedTestCase(std::string_view name, std::function<void()> body);
    };
}

#define BJIT_CHECK(condition) ::bjit::tests::check(static_cast<bool>(condition), #condition)
