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
            const bil::Instruction& prepared = source.Prepared.Instructions[index];
            target.Out.call({ .Run = prepared.Run, .Immediate = prepared.Immediate, .Auxiliary = prepared.Auxiliary, .Source = prepared.Source }, result, std::span(operands).first(shape.OperandCount), index);
            // The last operation is the terminator, whose handler always ends the block.
            const bool last = index + 1 == source.Code.Operations.size();
            target.Out.exit(ExitCode::Recorded, last ? ExitCondition::Always : ExitCondition::Ended, index);
        }

        Operand slotOf(const Host& host, const Home& home)
        {
            return memoryOperand(hostMemory(host.Context, static_cast<std::int32_t>(home.Offset), home.Size), Access::Read);
        }

        // Brings each part of guest state from where from has it to where to has it: the
        // homes stored in the host's order, then loaded in its reverse.
        void synchronize(Builder& out, const Host& host, std::span<const Location> from, std::span<const Location> to)
        {
            for (std::size_t i = 0; i < host.Homes.size(); i++)
            {
                if (from[i] == Location::Home && to[i] == Location::Slot)
                {
                    out.copy(slotOf(host, host.Homes[i]), hostOperand(host.Homes[i].Register, Access::Read));
                }
            }
            for (std::size_t i = host.Homes.size(); i-- > 0;)
            {
                if (from[i] == Location::Slot && to[i] == Location::Home)
                {
                    out.copy(hostOperand(host.Homes[i].Register, Access::Write), slotOf(host, host.Homes[i]));
                }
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

    const Form GenericForm{ .Name = "generic", .Cost = GenericCost, .Matches = &matchesAny, .Expand = &expandGeneric };

    std::expected<Covered, Failure> cover(const CoverSource& source, std::span<const Marker> markers, const Boundary& boundary, const FormTable& forms)
    {
        const std::size_t count = source.Code.Operations.size();
        if (source.Prepared.Instructions.size() != count)
        {
            return std::unexpected(Failure{ .Stage = "cover", .Operation = NoOperation, .Form = {}, .Reason = std::format("{} operations prepared, of {}", source.Prepared.Instructions.size(), count) });
        }
        Covered covered{ .Code = { .Start = source.Code.Start, .Registers = {}, .Instructions = {}, .Markers = {}, .Calls = {}, .LabelCount = 0 }, .GenericForms = 0 };
        Builder out(covered.Code);
        std::vector<std::uint32_t> registerOf(count, NoRegister);
        std::uint32_t landing = NoLabel;
        CoverTarget target{ .Out = out, .RegisterOf = registerOf, .Landing = landing };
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
            const Form* form = choose(source, index, forms);
            if (form == nullptr)
            {
                return std::unexpected(Failure{ .Stage = "cover", .Operation = index, .Form = {}, .Reason = "no form takes the operation" });
            }
            form->Expand(source, index, target);
            if (form == &GenericForm)
            {
                covered.GenericForms++;
            }
        }
        // Where the forms' accesses to the guest's memory go on if they fault, after the
        // terminator: the state is in the context there as where the block leaves through
        // the dispatcher, and the fault is the thread's stop.
        if (landing != NoLabel)
        {
            out.bind(landing);
            out.exit(ExitCode::Stopped, ExitCondition::Always);
        }
        return covered;
    }
}
