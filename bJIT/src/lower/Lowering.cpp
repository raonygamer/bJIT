#include "lower/Lowering.hpp"

#include "bil/Flags.hpp"
#include "lower/Allocation.hpp"
#include "lower/Boundary.hpp"
#include "lower/Cover.hpp"
#include "lower/FloatControl.hpp"
#include "lower/Placement.hpp"
#include "lower/Printer.hpp"
#include "lower/Schedule.hpp"
#include "lower/Settle.hpp"
#include "lower/Verifier.hpp"
#include "support/Log.hpp"
#include "support/Throughput.hpp"

#include <format>
#include <optional>
#include <utility>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        constexpr std::string_view StackStage = "stack";
        constexpr std::string_view CoverStage = "cover";
        constexpr std::string_view ScheduleStage = "schedule";
        constexpr std::string_view SettleStage = "settle";
        constexpr std::string_view FloatControlStage = "floatcontrol";
        constexpr std::string_view PlacementStage = "placement";
        constexpr std::string_view StackingStage = "stacking";

        // Without the host's forms, every operation has the generic one.
        constexpr FormTable GenericOnly{};

        constexpr bool has(LoweringOptimizations optimizations, LoweringOptimization optimization) noexcept
        {
            return (optimizations & static_cast<LoweringOptimizations>(optimization)) != 0;
        }

        // Keeps the text of the block a stage left where staged, and where checked, checks
        // it as far as the stages have taken it: the failure where it does not hold.
        std::optional<Failure> finish(std::string_view stage, const Block& code, const CoverSource& source, BlockStage reached, bool checked, bool staged, std::vector<StageText>& stages)
        {
            if (staged)
            {
                stages.push_back({ .Stage = stage, .Text = print(code, source.Target, &source.Code) });
            }
            if (!checked && !staged)
            {
                return std::nullopt;
            }
            const auto verified = verify(code, source.Target, reached);
            if (verified)
            {
                return std::nullopt;
            }
            const Violation& violation = verified.error();
            const std::uint32_t operation = violation.Instruction < code.Instructions.size() ? code.Instructions[violation.Instruction].Operation : NoOperation;
            return Failure{ .Stage = stage, .Operation = operation, .Form = {}, .Reason = std::format("instruction {}: {}", violation.Instruction, violation.Reason) };
        }
    }

    namespace
    {
        // Where a block has the guest's stack, and the role of each operation where it
        // computes on it in place; where it does not and might have, why.
        struct StackPlace
        {
            StackResidence Residence = StackResidence::Context;
            std::optional<StackCover> Cover;
            std::optional<StackRefusal> Refusal;
        };

        // The stubs carry the guest's stack in its home, always: a block that touches it
        // has it stored to the context first, its operations the context's, but where the
        // host does each in place and the forms have that.
        StackPlace placeStack(const CoverSource& source, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations)
        {
            if (!touchesStack(source.Code, source.Target))
            {
                return { .Residence = StackResidence::Passed, .Cover = std::nullopt, .Refusal = std::nullopt };
            }
            if (!has(optimizations, LoweringOptimization::InPlace) || !has(optimizations, LoweringOptimization::Forms) || source.Target.CoverStack == nullptr)
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = std::nullopt };
            }
            auto roles = source.Target.CoverStack(source.Code, markers, has(optimizations, LoweringOptimization::Transcendentals));
            if (!roles)
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = roles.error() };
            }
            if (!takesInPlace(source, *roles, forms))
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = StackRefusal{ .Operation = NoOperation, .Reason = "the forms have none in place for a role" } };
            }
            return { .Residence = StackResidence::Resident, .Cover = std::move(*roles), .Refusal = std::nullopt };
        }
    }

    bool residesInPlace(const CoverSource& source, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations, const Log& log, std::optional<StackRefusal>* refusal)
    {
        const StackPlace stack = placeStack(source, markers, forms, optimizations);
        if (refusal != nullptr)
        {
            *refusal = stack.Refusal;
        }
        // The census of what keeps blocks from computing in place: the operation, by
        // its opcode and type, and what of it.
        if (stack.Refusal)
        {
            const bool named = stack.Refusal->Operation < source.Code.Operations.size();
            const bil::Operation* const operation = named ? &source.Code.Operations[stack.Refusal->Operation] : nullptr;
            log.print(LogCategory::Lowering, "{} 0x{:08X}: stored, {}.{}: {}", StackStage, source.Code.Start, named ? bil::info(operation->Code).Name : std::string_view("none"), named ? bil::typeName(operation->DataType) : std::string_view("none"), stack.Refusal->Reason);
        }
        return stack.Residence == StackResidence::Resident;
    }

    std::expected<Lowering, Failure> lower(const CoverSource& given, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations, const Log& log, LoweringCheck check, bool staged)
    {
        const Address start = given.Code.Start;
        const bool everyStage = check == LoweringCheck::EveryStage;
        // A host with no x87 stack has no instruction of x87 values, and nothing to stack:
        // placement is its last stage.
        const bool stacks = given.Target.Stack != nullptr;
        Throughput::Stages stages(TranslationStage::Residence);
        const StackPlace stack = placeStack(given, markers, forms, optimizations);
        stages.next(TranslationStage::Cover);
        const CoverSource source{ .Code = given.Code, .Prepared = given.Prepared, .Target = given.Target, .Markers = given.Markers, .Stack = stack.Cover ? &*stack.Cover : nullptr };
        const Boundary edges = boundary(source.Target, has(optimizations, LoweringOptimization::Homes), has(optimizations, LoweringOptimization::Transitions), stack.Residence);
        auto covered = cover(source, markers, edges, has(optimizations, LoweringOptimization::Forms) ? forms : GenericOnly, has(optimizations, LoweringOptimization::Demand), has(optimizations, LoweringOptimization::Writes), has(optimizations, LoweringOptimization::Immediates), has(optimizations, LoweringOptimization::Fused), has(optimizations, LoweringOptimization::Calls), has(optimizations, LoweringOptimization::Found), has(optimizations, LoweringOptimization::Addresses), has(optimizations, LoweringOptimization::Marks), has(optimizations, LoweringOptimization::Indexed), has(optimizations, LoweringOptimization::Absolute), has(optimizations, LoweringOptimization::Landings));
        if (!covered)
        {
            return std::unexpected(std::move(covered.error()));
        }
        Lowering lowering{ .Code = std::move(covered->Code), .SlotCount = 0, .GenericForms = covered->GenericForms, .Stack = stack.Residence, .Vendor = covered->Vendor, .Forms = std::move(covered->Forms), .Stages = {} };
        const std::vector<std::uint32_t> generic = std::move(covered->GenericOperations);
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(CoverStage, lowering.Code, source, BlockStage::Covered, everyStage, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} operations, {} generic, {} instructions", CoverStage, start, source.Code.Operations.size(), lowering.GenericForms, lowering.Code.Instructions.size());
        // The census: each operation no form took, by its opcode and type.
        for (const std::uint32_t index : generic)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            // A flagsof by its kind, and whether its operand 1 is a constant.
            if (operation.Code == bil::Opcode::FlagsOf)
            {
                const bil::FlagsDefinition& definition = bil::definitionOf(bil::kindOf(operation.Auxiliary));
                const bool constant = definition.DataOperands > 1 && source.Code.Operations[operation.Operands[1]].Code == bil::Opcode::Const;
                log.print(LogCategory::Lowering, "{} 0x{:08X}: generic {}.{}.{}{}", CoverStage, start, bil::info(operation.Code).Name, definition.Name, bil::typeName(bil::widthOf(operation.Auxiliary)), constant ? " by a constant" : "");
                continue;
            }
            log.print(LogCategory::Lowering, "{} 0x{:08X}: generic {}.{}", CoverStage, start, bil::info(operation.Code).Name, bil::typeName(operation.DataType));
        }

        stages.next(TranslationStage::Schedule);
        auto scheduled = schedule(std::move(lowering.Code), source.Target, has(optimizations, LoweringOptimization::Schedule));
        if (!scheduled)
        {
            return std::unexpected(std::move(scheduled.error()));
        }
        lowering.Code = std::move(scheduled->Code);
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(ScheduleStage, lowering.Code, source, BlockStage::Covered, everyStage, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} groups, {} moved", ScheduleStage, start, scheduled->Groups, scheduled->Moved);

        stages.next(TranslationStage::Settle);
        auto settled = settle(std::move(lowering.Code), source.Target, has(optimizations, LoweringOptimization::Flags));
        if (!settled)
        {
            return std::unexpected(std::move(settled.error()));
        }
        lowering.Code = std::move(settled->Code);
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(SettleStage, lowering.Code, source, BlockStage::Settled, everyStage, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} reads kept, {} tested, {} values made", SettleStage, start, settled->Kept, settled->Tested, settled->Made);

        stages.next(TranslationStage::FloatControl);
        const std::size_t covering = lowering.Code.Instructions.size();
        writeControls(lowering.Code, source.Target, has(optimizations, LoweringOptimization::Transitions));
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(FloatControlStage, lowering.Code, source, BlockStage::Settled, everyStage, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} control writes", FloatControlStage, start, lowering.Code.Instructions.size() - covering);

        stages.next(TranslationStage::Placement);
        auto placed = has(optimizations, LoweringOptimization::Registers) ? allocate(lowering.Code, source.Target, liveness(lowering.Code, source.Target, has(optimizations, LoweringOptimization::Found)), { .Targeted = has(optimizations, LoweringOptimization::Targets), .Kept = has(optimizations, LoweringOptimization::Kept), .Borrowed = has(optimizations, LoweringOptimization::Borrowed), .Remade = has(optimizations, LoweringOptimization::Remade), .Narrowed = has(optimizations, LoweringOptimization::Narrowed) }) : place(lowering.Code, source.Target);
        if (!placed)
        {
            return std::unexpected(std::move(placed.error()));
        }
        const std::size_t registers = lowering.Code.Registers.size();
        const auto unplaced = static_cast<std::ptrdiff_t>(lowering.Code.Instructions.size());
        lowering.Code = std::move(placed->Code);
        lowering.SlotCount = placed->SlotCount;
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(PlacementStage, lowering.Code, source, BlockStage::Placed, everyStage || !stacks, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} registers, {} slots, {} copies", PlacementStage, start, registers, lowering.SlotCount, static_cast<std::ptrdiff_t>(lowering.Code.Instructions.size()) - unplaced);

        if (stacks)
        {
            stages.next(TranslationStage::Stacking);
            const std::size_t placing = lowering.Code.Instructions.size();
            source.Target.Stack(lowering.Code, lowering.SlotCount, has(optimizations, LoweringOptimization::Stack), has(optimizations, LoweringOptimization::Frames));
            stages.next(TranslationStage::Verify);
            if (auto failure = finish(StackingStage, lowering.Code, source, BlockStage::Stacked, true, staged, lowering.Stages))
            {
                return std::unexpected(std::move(*failure));
            }
            log.print(LogCategory::Lowering, "{} 0x{:08X}: {} stack instructions", StackingStage, start, lowering.Code.Instructions.size() - placing);
        }
        return lowering;
    }
}
