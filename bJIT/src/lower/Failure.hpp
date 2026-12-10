#pragma once

#include "lower/Block.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace bjit::lower
{
    // Why a block was not lowered: the stage that could not go on, the bIL operation and
    // the form it was at, where it was at one, and the reason. A stage that fails leaves
    // nothing of the block behind.
    struct Failure
    {
        std::string_view Stage;
        std::uint32_t Operation = NoOperation;
        std::string_view Form;
        std::string Reason;
    };

    // The stage of a failure where the markers' plan of the stores' marks did not stand:
    // without it, the block may be lowered, see Marker::Marks.
    constexpr std::string_view UnplannedMarks = "marks";
}
