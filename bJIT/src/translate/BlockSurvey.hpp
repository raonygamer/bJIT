#pragma once

#include <bjit/Error.hpp>
#include <bjit/Survey.hpp>

namespace bjit
{
    class Translator;

    // Recompiler::survey: lowers the block at entry and translates it directly by translator,
    // times each from what every thread translated in between, and frees both.
    Result<BlockSurvey> surveyBlock(const Translator& translator, Address entry);
}
