#pragma once

#include "lower/Block.hpp"
#include "lower/Failure.hpp"
#include "lower/Form.hpp"

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bjit
{
    class Log;
}

namespace bjit::lower
{
    // A block as a stage left it, as Printer writes it.
    struct StageText
    {
        std::string_view Stage;
        std::string Text;
    };

    // A bIL block lowered as far as the stages that are not a host's own take it: what a
    // host's encoder makes its code of.
    struct Lowering
    {
        // The block as placed: its instructions name registers of the host's and spill
        // slots, and no virtual register.
        Block Code;
        // How many spill slots the block's frame has.
        std::uint32_t SlotCount = 0;
        // How many operations the generic form took.
        std::uint32_t GenericForms = 0;
        // The block after each stage that changed it, where they were asked for.
        std::vector<StageText> Stages;
    };

    // Runs the stages on source, in the order docs/lowering.md gives, the verifier after
    // each that changes the block: Boundary, Cover with forms and the generic form,
    // FloatControl and Placement. Schedule, Settle and Stacking have nothing to do yet:
    // bIL's order stands, flags are values in their slots, and no x87 value is in a
    // register. Each stage tells log of its work, and where staged, leaves its block's
    // text.
    std::expected<Lowering, Failure> lower(const CoverSource& source, std::span<const Marker> markers, const FormTable& forms, const Log& log, bool staged);
}
