#include "lower/Cover.hpp"

#include <array>
#include <cstddef>
#include <format>
#include <optional>

namespace bjit::lower
{
    namespace
    {
        constexpr std::uint32_t GenericCost = UINT32_MAX;

        bool matchesAny(const CoverSource&, std::uint32_t)
        {
            return true;
        }

        void expandGeneric(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const bil::OpcodeInfo& shape = bil::info(operation.Code);
            std::array<std::uint32_t, bil::MaxOperandCount> operands{};
            for (std::uint32_t i = 0; i < shape.OperandCount; i++)
            {
                operands[i] = target.RegisterOf[operation.Operands[i]];
            }
            std::optional<std::uint32_t> result;
            if (shape.HasResult)
            {
                result = target.Out.add(operation.DataType);
                target.RegisterOf[index] = *result;
            }
            // A handler that touches guest state, may end the block or may fault finds
            // the state in the context, and leaves it there: as where the block leaves
            // through the dispatcher, which it does where the handler ended it. Any
            // other only computes, and has in the context what its call may change.
            const bil::Effects effects = bil::effects(operation.Code);
            const std::vector<Location>& across = effects != 0 ? target.Edge.Dispatched : target.Edge.Called;
            synchronize(target.Out, source.Target, target.Edge.Within, across, index);
            const bil::Instruction& prepared = source.Prepared.Instructions[index];
            target.Out.call({ .Run = prepared.Run, .Immediate = prepared.Immediate, .Auxiliary = prepared.Auxiliary, .Source = prepared.Source }, result, std::span(operands).first(shape.OperandCount), index);
            // The last operation is the terminator, whose handler always ends the block.
            const bool last = index + 1 == source.Code.Operations.size();
            if (bil::has(effects, bil::Effect::Leaves))
            {
                target.Out.exit(ExitCode::Recorded, last ? ExitCondition::Always : ExitCondition::Ended, index);
            }
            if (!last)
            {
                synchronize(target.Out, source.Target, across, target.Edge.Within, index);
            }
        }

        // The cheapest of its opcode's forms that takes the operation at index, or else the
        // generic form.
        const Form* choose(const CoverSource& source, std::uint32_t index, const FormTable& forms)
        {
            const Form* chosen = nullptr;
            for (const Form& form : forms[static_cast<std::size_t>(source.Code.Operations[index].Code)])
            {
                if ((chosen == nullptr || form.Cost < chosen->Cost) && form.Matches(source, index))
                {
                    chosen = &form;
                }
            }
            if (chosen == nullptr && GenericForm.Matches(source, index))
            {
                chosen = &GenericForm;
            }
            return chosen;
        }
    }

    const Form GenericForm{ .Name = "generic", .Cost = GenericCost, .Matches = &matchesAny, .Expand = &expandGeneric, .ConditionsRead = 0, .Left = ConditionLeft::None };

    bool matchesExit(const CoverSource&, std::uint32_t)
    {
        return true;
    }

    void exitLinked(const CoverSource& source, std::uint32_t index, CoverTarget& target, Address to)
    {
        synchronize(target.Out, source.Target, target.Edge.Within, target.Edge.Linked, index);
        target.Out.exit(ExitCode::Linked, ExitCondition::Always, index, to);
    }

    void expandLinkedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        exitLinked(source, index, target, static_cast<Address>(source.Code.Operations[index].Immediate));
    }

    void expandIndirectExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        const Host& host = source.Target;
        // Before the homes are loaded: until then one may hold a register of the block's.
        const std::uint32_t address = target.RegisterOf[source.Code.Operations[index].Operands[0]];
        target.Out.copy(hostOperand(host.ExitTarget, Access::Write), virtualOperand(address, Access::Read), index);
        synchronize(target.Out, host, target.Edge.Within, target.Edge.Linked, index);
        target.Out.exit(ExitCode::Indirect, ExitCondition::Always, index);
    }

    void expandDispatchedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        synchronize(target.Out, source.Target, target.Edge.Within, target.Edge.Dispatched, index);
        target.Out.exit(ExitCode::Dispatched, ExitCondition::Always, index, static_cast<Address>(source.Code.Operations[index].Immediate));
    }

    void exitStopping(const CoverSource& source, std::uint32_t index, CoverTarget& target, StopReason reason, FaultKind fault)
    {
        synchronize(target.Out, source.Target, target.Edge.Within, target.Edge.Dispatched, index);
        target.Out.stop({ .Reason = reason, .Fault = fault, .Source = source.Code.Operations[index].Source }, index);
    }

    void expandStop(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        // As the interpreter's handler records it: a stop that is no fault has the first
        // of the faults' kinds.
        exitStopping(source, index, target, static_cast<StopReason>(source.Code.Operations[index].Immediate), FaultKind::AccessViolation);
    }

    std::expected<Covered, Failure> cover(const CoverSource& source, std::span<const Marker> markers, const Boundary& boundary, const FormTable& forms, bool demanded)
    {
        const std::size_t count = source.Code.Operations.size();
        if (source.Prepared.Instructions.size() != count)
        {
            return std::unexpected(Failure{ .Stage = "cover", .Operation = NoOperation, .Form = {}, .Reason = std::format("{} operations prepared, of {}", source.Prepared.Instructions.size(), count) });
        }
        Covered covered{ .Code = { .Start = source.Code.Start, .Registers = {}, .Instructions = {}, .Markers = {}, .Calls = {}, .Stops = {}, .Truths = {}, .LabelCount = 0 }, .GenericForms = 0 };
        Builder out(covered.Code);
        std::vector<std::uint32_t> registerOf(count, NoRegister);
        std::vector<FlagRead> conditionOf(count);
        // Every operation's form, then what the forms need of one another's values: a
        // form is chosen by the source alone, so the demand is of forms that stand.
        std::vector<const Form*> chosen(count, nullptr);
        for (std::uint32_t index = 0; index < count; index++)
        {
            chosen[index] = choose(source, index, forms);
            if (chosen[index] == nullptr)
            {
                return std::unexpected(Failure{ .Stage = "cover", .Operation = index, .Form = {}, .Reason = "no form takes the operation" });
            }
        }
        const Demand wanted = demand(source, chosen, !demanded);
        std::uint32_t landing = NoLabel;
        CoverTarget target{ .Out = out, .RegisterOf = registerOf, .ConditionOf = conditionOf, .Wanted = wanted, .Landing = landing, .Edge = boundary };
        const Host& host = source.Target;
        synchronize(out, host, boundary.Entry, boundary.Within);
        std::size_t marked = 0;
        // The markers of the instructions up to the one at address, each once.
        const auto mark = [&](Address address)
        {
            for (; marked < markers.size() && markers[marked].At <= address; marked++)
            {
                const Marker& marker = markers[marked];
                const bool seen = marker.Hooked || marker.Watched;
                if (seen)
                {
                    synchronize(out, host, boundary.Within, boundary.Seen);
                }
                out.marker(marker);
                if (seen)
                {
                    synchronize(out, host, boundary.Seen, boundary.Within);
                }
            }
        };
        for (std::uint32_t index = 0; index < count; index++)
        {
            // Before the terminator, every instruction left: nothing follows it.
            mark(index + 1 == count ? UINT32_MAX : source.Code.Operations[index].Source);
            const Form* form = chosen[index];
            form->Expand(source, index, target);
            if (form == &GenericForm)
            {
                covered.GenericForms++;
            }
        }
        // Where the forms' accesses to the guest's memory go on if they fault, after the
        // terminator: the state is brought to the context there as where the block leaves
        // through the dispatcher, and the fault is the thread's stop.
        if (landing != NoLabel)
        {
            out.bind(landing);
            synchronize(out, host, boundary.Within, boundary.Dispatched);
            out.exit(ExitCode::Stopped, ExitCondition::Always);
        }
        return covered;
    }
}
