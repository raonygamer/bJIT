#include "lower/Lowering.hpp"

#include "lower/Boundary.hpp"
#include "lower/Cover.hpp"
#include "lower/FloatControl.hpp"
#include "lower/Printer.hpp"
#include "lower/Verifier.hpp"
#include "support/Log.hpp"

#include <format>
#include <optional>
#include <utility>

namespace bjit::lower
{
    namespace
    {
        constexpr std::string_view CoverStage = "cover";
        constexpr std::string_view FloatControlStage = "floatcontrol";
        constexpr std::string_view PlacementStage = "placement";

        // Checks the block stage left, and keeps its text where staged: the failure where
        // it does not hold.
        std::optional<Failure> finish(std::string_view stage, const Block& code, const CoverSource& source, bool staged, std::vector<StageText>& stages)
        {
            if (staged)
            {
                stages.push_back({ .Stage = stage, .Text = print(code, source.Target, &source.Code) });
            }
            const auto verified = verify(code);
            if (verified)
            {
                return std::nullopt;
            }
            const Violation& violation = verified.error();
            const std::uint32_t operation = violation.Instruction < code.Instructions.size() ? code.Instructions[violation.Instruction].Operation : NoOperation;
            return Failure{ .Stage = stage, .Operation = operation, .Form = {}, .Reason = std::format("instruction {}: {}", violation.Instruction, violation.Reason) };
        }
    }

    std::expected<Lowering, Failure> lower(const CoverSource& source, std::span<const Marker> markers, std::span<const Form> forms, const Log& log, bool staged)
    {
        const Address start = source.Code.Start;
        const Boundary edges = boundary(source.Target);
        auto covered = cover(source, markers, edges, forms);
        if (!covered)
        {
            return std::unexpected(std::move(covered.error()));
        }
        Lowering lowering{ .Code = std::move(covered->Code), .Places = {}, .GenericForms = covered->GenericForms, .Stages = {} };
        if (auto failure = finish(CoverStage, lowering.Code, source, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} operations, {} generic, {} instructions", CoverStage, start, source.Code.Operations.size(), lowering.GenericForms, lowering.Code.Instructions.size());

        const std::size_t before = lowering.Code.Instructions.size();
        writeControls(lowering.Code, source.Target);
        if (auto failure = finish(FloatControlStage, lowering.Code, source, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} control writes", FloatControlStage, start, lowering.Code.Instructions.size() - before);

        lowering.Places = place(lowering.Code);
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} registers, {} slots", PlacementStage, start, lowering.Code.Registers.size(), lowering.Places.SlotCount);
        return lowering;
    }
}
