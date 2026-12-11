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
#include <bjit/Execution.hpp>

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

        // Checks the block a stage left, as far as the stages have taken it, and keeps
        // its text where staged: the failure where it does not hold.
        std::optional<Failure> finish(std::string_view stage, const Block& code, const CoverSource& source, BlockStage reached, bool staged, std::vector<StageText>& stages)
        {
            if (staged)
            {
                stages.push_back({ .Stage = stage, .Text = print(code, source.Target, &source.Code) });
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
            // How many of the guest's entries the host's stack holds before the block's
            // first operation: see Boundary::Depth.
            std::uint8_t Depth = 0;
        };

        constexpr std::uint32_t HostStackDepth = 8;

        // How many entries a block that computes on the stack in place needs the host's
        // to hold before its first operation, entered with entered of them: as many as it
        // reaches below its entry's top, at least. None where some place would hold more
        // than the host's stack does, or pop what it does not hold.
        std::optional<std::uint8_t> depthNeeded(const bil::Block& code, const bil::SlotArray& stack, std::uint8_t entered)
        {
            // Below the entry's top, by the pushes and pops so far; and once the stack is
            // made empty, which entries hold a value is known whole.
            std::int32_t offset = 0;
            std::int32_t reached = 0;
            std::optional<std::int32_t> known;
            for (const bil::Operation& operation : code.Operations)
            {
                if (!namesStack(operation, stack))
                {
                    continue;
                }
                const auto count = static_cast<std::int32_t>(operation.Auxiliary);
                switch (operation.Code)
                {
                case bil::Opcode::GetStateFromTop:
                case bil::Opcode::SetStateFromTop:
                    if (!known)
                    {
                        reached = std::max(reached, count + 1 - offset);
                    }
                    else if (count >= *known && operation.Code == bil::Opcode::GetStateFromTop)
                    {
                        return std::nullopt;
                    }
                    break;
                case bil::Opcode::PushState:
                    offset++;
                    if (known)
                    {
                        ++*known;
                    }
                    break;
                case bil::Opcode::PopState:
                    if (!known)
                    {
                        reached = std::max(reached, count - offset);
                    }
                    else if (count > *known)
                    {
                        return std::nullopt;
                    }
                    else
                    {
                        *known -= count;
                    }
                    offset -= count;
                    break;
                case bil::Opcode::HoldState:
                    known = 0;
                    break;
                default:
                    break;
                }
            }
            const std::int32_t depth = std::max<std::int32_t>(entered, reached);
            // The most it holds, from the depth by the same steps.
            std::int32_t held = depth;
            std::int32_t most = depth;
            for (const bil::Operation& operation : code.Operations)
            {
                if (!namesStack(operation, stack))
                {
                    continue;
                }
                if (operation.Code == bil::Opcode::PushState)
                {
                    most = std::max(most, ++held);
                }
                else if (operation.Code == bil::Opcode::PopState)
                {
                    held -= static_cast<std::int32_t>(operation.Auxiliary);
                }
                else if (operation.Code == bil::Opcode::HoldState)
                {
                    held = 0;
                }
            }
            if (most > static_cast<std::int32_t>(HostStackDepth))
            {
                return std::nullopt;
            }
            return static_cast<std::uint8_t>(depth);
        }

        // A block that touches the guest's stack has it stored to the context first, its
        // operations the context's, but where the host does each in place, the forms have
        // that, and the host's stack holds every entry the block reaches.
        StackPlace placeStack(const CoverSource& source, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations)
        {
            const std::uint8_t entered = source.EntryDepth;
            if (!has(optimizations, LoweringOptimization::Resident))
            {
                return { .Residence = StackResidence::Context, .Cover = std::nullopt, .Refusal = std::nullopt, .Depth = 0 };
            }
            if (!touchesStack(source.Code, source.Target))
            {
                return { .Residence = StackResidence::Passed, .Cover = std::nullopt, .Refusal = std::nullopt, .Depth = entered };
            }
            if (!has(optimizations, LoweringOptimization::InPlace) || !has(optimizations, LoweringOptimization::Forms) || source.Target.CoverStack == nullptr)
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = std::nullopt, .Depth = entered };
            }
            auto roles = source.Target.CoverStack(source.Code, markers, has(optimizations, LoweringOptimization::Transcendentals));
            if (!roles)
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = roles.error(), .Depth = entered };
            }
            if (!takesInPlace(source, *roles, forms))
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = StackRefusal{ .Operation = NoOperation, .Reason = "the forms have none in place for a role" }, .Depth = entered };
            }
            const bil::SlotArray* const stack = stackOf(source.Code, source.Target);
            const std::optional<std::uint8_t> depth = stack != nullptr ? depthNeeded(source.Code, *stack, entered) : std::optional<std::uint8_t>(entered);
            if (!depth)
            {
                return { .Residence = StackResidence::Stored, .Cover = std::nullopt, .Refusal = StackRefusal{ .Operation = NoOperation, .Reason = "the host's stack does not hold every entry the block reaches" }, .Depth = entered };
            }
            return { .Residence = StackResidence::Resident, .Cover = std::move(*roles), .Refusal = std::nullopt, .Depth = *depth };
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

    std::expected<Lowering, Failure> lower(const CoverSource& given, std::span<const Marker> markers, const FormTable& forms, LoweringOptimizations optimizations, const Log& log, bool staged)
    {
        const Address start = given.Code.Start;
        Throughput::Stages stages(TranslationStage::Residence);
        const StackPlace stack = placeStack(given, markers, forms, optimizations);
        stages.next(TranslationStage::Cover);
        const CoverSource source{ .Code = given.Code, .Prepared = given.Prepared, .Target = given.Target, .Markers = given.Markers, .Stack = stack.Cover ? &*stack.Cover : nullptr, .EntryDepth = given.EntryDepth };
        const Boundary edges = boundary(source.Target, has(optimizations, LoweringOptimization::Homes), has(optimizations, LoweringOptimization::Transitions), stack.Residence, given.EntryDepth, stack.Depth, unsafeX87());
        auto covered = cover(source, markers, edges, has(optimizations, LoweringOptimization::Forms) ? forms : GenericOnly, has(optimizations, LoweringOptimization::Demand), has(optimizations, LoweringOptimization::Writes), has(optimizations, LoweringOptimization::Immediates), has(optimizations, LoweringOptimization::Fused), has(optimizations, LoweringOptimization::Calls), has(optimizations, LoweringOptimization::Found), has(optimizations, LoweringOptimization::Addresses), has(optimizations, LoweringOptimization::Marks), has(optimizations, LoweringOptimization::Indexed), has(optimizations, LoweringOptimization::Absolute), has(optimizations, LoweringOptimization::Landings));
        if (!covered)
        {
            return std::unexpected(std::move(covered.error()));
        }
        Lowering lowering{ .Code = std::move(covered->Code), .SlotCount = 0, .GenericForms = covered->GenericForms, .Stack = stack.Residence, .Vendor = covered->Vendor, .Forms = std::move(covered->Forms), .Stages = {} };
        const std::vector<std::uint32_t> generic = std::move(covered->GenericOperations);
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(CoverStage, lowering.Code, source, BlockStage::Covered, staged, lowering.Stages))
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
        if (auto failure = finish(ScheduleStage, lowering.Code, source, BlockStage::Covered, staged, lowering.Stages))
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
        if (auto failure = finish(SettleStage, lowering.Code, source, BlockStage::Settled, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} reads kept, {} tested, {} values made", SettleStage, start, settled->Kept, settled->Tested, settled->Made);

        stages.next(TranslationStage::FloatControl);
        const std::size_t covering = lowering.Code.Instructions.size();
        writeControls(lowering.Code, source.Target, has(optimizations, LoweringOptimization::Transitions));
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(FloatControlStage, lowering.Code, source, BlockStage::Settled, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} control writes", FloatControlStage, start, lowering.Code.Instructions.size() - covering);

        stages.next(TranslationStage::Placement);
        auto placed = has(optimizations, LoweringOptimization::Registers) ? allocate(lowering.Code, source.Target, liveness(lowering.Code, source.Target, has(optimizations, LoweringOptimization::Found)), has(optimizations, LoweringOptimization::Targets), has(optimizations, LoweringOptimization::Kept), has(optimizations, LoweringOptimization::Borrowed)) : place(lowering.Code, source.Target);
        if (!placed)
        {
            return std::unexpected(std::move(placed.error()));
        }
        const std::size_t registers = lowering.Code.Registers.size();
        const auto unplaced = static_cast<std::ptrdiff_t>(lowering.Code.Instructions.size());
        lowering.Code = std::move(placed->Code);
        lowering.SlotCount = placed->SlotCount;
        stages.next(TranslationStage::Verify);
        if (auto failure = finish(PlacementStage, lowering.Code, source, BlockStage::Placed, staged, lowering.Stages))
        {
            return std::unexpected(std::move(*failure));
        }
        log.print(LogCategory::Lowering, "{} 0x{:08X}: {} registers, {} slots, {} copies", PlacementStage, start, registers, lowering.SlotCount, static_cast<std::ptrdiff_t>(lowering.Code.Instructions.size()) - unplaced);

        // A host with no x87 stack has no instruction of x87 values, and nothing to stack.
        if (source.Target.Stack != nullptr)
        {
            stages.next(TranslationStage::Stacking);
            const std::size_t placing = lowering.Code.Instructions.size();
            source.Target.Stack(lowering.Code, lowering.SlotCount, has(optimizations, LoweringOptimization::Stack), has(optimizations, LoweringOptimization::Frames));
            stages.next(TranslationStage::Verify);
            if (auto failure = finish(StackingStage, lowering.Code, source, BlockStage::Stacked, staged, lowering.Stages))
            {
                return std::unexpected(std::move(*failure));
            }
            log.print(LogCategory::Lowering, "{} 0x{:08X}: {} stack instructions", StackingStage, start, lowering.Code.Instructions.size() - placing);
        }
        return lowering;
    }
}
