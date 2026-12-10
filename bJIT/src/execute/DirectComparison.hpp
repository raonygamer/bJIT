#pragma once

#include "translate/CodeCache.hpp"

namespace bjit
{
    struct ExecutionEnvironment;

    // For BlockComparison::Direct: translates the block lowered was lowered from directly,
    // discards that code, and logs where the two differ (LogCategory::Comparison). On the
    // thread that lowered it.
    void compareWithDirect(const ExecutionEnvironment& environment, const TranslatedBlock& lowered);
}
