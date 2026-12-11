#pragma once

#include "lower/Block.hpp"
#include "lower/Failure.hpp"
#include "lower/Form.hpp"

#include <bjit/Execution.hpp>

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
        // Where the block has the guest's stack that the host keeps in its own.
        StackResidence Stack = StackResidence::Context;
        // Whether a form it took is Form::Vendor: its results may differ from the
        // interpreter's in their last bits.
        bool Vendor = false;
        // Covered::Forms: the form each of the source's operations took.
        std::vector<const Form*> Forms;
        // The block after each stage that changed it, where they were asked for.
        std::vector<StageText> Stages;
    };

    // Whether lower has the block compute on the guest's stack in the host's, in place:
    // with LoweringOptimization::Resident and InPlace, where the host has a role for
    // every operation of the stack's and forms a form in place for each. A block that
    // is not, and has operations from the stack's top, is better lowered with them
    // expanded: lower takes them as they are by their handlers. Tells log which
    // operation keeps a block from it, and why.
    // Where refusal is given, it becomes what keeps the block from it, if anything does.
    bool residesInPlace(const CoverSource& source, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations, const Log& log, std::optional<StackRefusal>* refusal = nullptr);

    // Runs the stages on source, in the order docs/lowering.md gives: Boundary, Cover with the host's forms and the generic form, Schedule, Settle,
    // FloatControl and Placement. Stacking has nothing to do yet: no x87 value is in a
    // register. Each stage runs its plain version but where optimizations has its
    // optimization: without Forms, Cover takes every operation by the generic form;
    // without Demand, every value has its register; without Schedule, bIL's order
    // stands; without Homes, Boundary has all of guest state in the context within the
    // block; without Flags, Settle reads every condition from a value; without Registers, Placement
    // has every virtual register in its spill slot between instructions. Each stage tells
    // log of its work, and where staged, leaves its block's text. The verifier checks the
    // block the last stage leaves, and with LoweringCheck::EveryStage or where staged,
    // each stage's.
    std::expected<Lowering, Failure> lower(const CoverSource& source, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations, const Log& log, LoweringCheck check, bool staged);
}
