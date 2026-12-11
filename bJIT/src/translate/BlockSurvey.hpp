#pragma once

#include <bjit/Error.hpp>
#include <bjit/Survey.hpp>

namespace bjit
{
    class Translator;

    // Recompiler::survey: lowers the block at entry and translates it directly by translator,
    // times each from what every thread translated in between, and frees both. The lowering
    // is entered with depth entries of the guest's x87 stack in the host's.
    Result<BlockSurvey> surveyBlock(const Translator& translator, Address entry, std::uint8_t depth);
}
