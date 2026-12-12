#pragma once

#include <functional>
#include <source_location>
#include <string_view>

namespace bjit::tests
{
    /// Records a failed expectation; the test run fails when any were recorded.
    ///
    /// @param condition Whether the expectation held; nothing is recorded when it did.
    /// @param expression The expectation's source text, printed when it failed.
    /// @param location Where the expectation is, printed when it failed.
    void Check(bool condition, std::string_view expression, std::source_location location = std::source_location::current());

    /// Registers a test case to run from main.
    struct TestCase
    {
        /// Adds a test case to the ones main runs, in the order registered.
        ///
        /// @param name What the test case shows, printed with its result and matched by
        ///             --only.
        /// @param body Runs the test case, recording failures with BJIT_CHECK.
        TestCase(std::string_view name, std::function<void()> body);
    };
}

/// Checks an expectation, recording it with its source text and location where it fails.
///
/// @param condition The expression expected to be true.
#define BJIT_CHECK(condition) ::bjit::tests::Check(static_cast<bool>(condition), #condition)
