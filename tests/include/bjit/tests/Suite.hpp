#pragma once

namespace bjit::tests
{
    /// Runs one suite in a fresh process. The addressing mode belongs to the process.
    ///
    /// @param argc Count including the program name.
    /// @param argv Program name and suite options.
    /// @return Zero on success, one for failed checks, two for invalid selectors.
    int Run(int argc, char** argv);
}
