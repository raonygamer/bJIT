#include "lower/Cover.hpp"

#include <algorithm>
#include <array>
#include <bitset>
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

        bool isControl(HostRegister reg) noexcept
        {
            return reg.Class == RegisterClass::VectorControl || reg.Class == RegisterClass::FloatControl;
        }

        // Whether the operation touches no guest state and computes an integer from
        // integers: its handler has no arithmetic that the control registers govern.
        bool computesIntegers(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            if (bil::effects(operation.Code) != 0 || !bil::isIn(operation.DataType, bil::BitTypeMask))
            {
                return false;
            }
            for (std::uint32_t i = 0; i < bil::operandCount(operation); i++)
            {
                if (!bil::isIn(source.Code.Operations[operation.Operands[i]].DataType, bil::BitTypeMask))
                {
                    return false;
                }
            }
            return true;
        }

        void expandGeneric(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const Host& host = source.Target;
            const std::uint32_t operandCount = bil::operandCount(operation);
            std::array<std::uint32_t, bil::MaxOperandCount> operands{};
            // A flags value is a flags register, and the handler's cell holds the flags
            // whole: made where the register is read, and the register made of the
            // result's.
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operands[i] = target.RegisterOf[operation.Operands[i]];
                if (source.Code.Operations[operation.Operands[i]].DataType == bil::Type::Flags)
                {
                    const std::uint32_t whole = target.Out.add(bil::Type::I64);
                    host.MakeFlags(target.Out, whole, operands[i], index);
                    operands[i] = whole;
                }
            }
            std::optional<std::uint32_t> result;
            std::uint32_t flagsResult = NoRegister;
            if (bil::info(operation.Code).HasResult && operation.DataType == bil::Type::Flags)
            {
                result = target.Out.add(bil::Type::I64);
                flagsResult = target.Out.add(bil::Type::Flags);
                target.RegisterOf[index] = flagsResult;
            }
            else if (bil::info(operation.Code).HasResult)
            {
                result = target.Out.add(operation.DataType);
                target.RegisterOf[index] = *result;
            }
            // A handler that touches guest state, may end the block or may fault finds
            // the state in the context, and leaves it there: as where the block leaves
            // through the dispatcher, which it does where the handler ended it. Any
            // other only computes, and has in the context what its call may change.
            // A handler that only computes integers runs with whatever the control
            // registers hold, where the contract is lazy; any other needs the host's own
            // values there, which FloatControl loads, so the guest's are in the context.
            const Boundary& edge = target.Edge;
            const bil::Effects effects = bil::effects(operation.Code);
            // A handler that touches guest state finds the status flags in the context.
            if (effects != 0)
            {
                storeStatus(source, target, index);
            }
            const bool controls = !edge.Lazy || effects != 0 || !computesIntegers(source, index);
            const auto leaves = [&](std::size_t part)
            {
                return effects != 0 || edge.Changed[part] || (controls && isControl(host.Homes[part].Register));
            };
            for (std::size_t part = 0; part < host.Homes.size(); part++)
            {
                if (leaves(part))
                {
                    bring(target.Out, host, edge, target.Held, part, Location::Slot, index);
                }
            }
            const bil::Instruction& prepared = source.Prepared.Instructions[index];
            target.Out.call({ .Run = prepared.Run, .Immediate = prepared.Immediate, .Auxiliary = prepared.Auxiliary, .Source = prepared.Source, .HostControls = controls }, result, std::span(operands).first(operandCount), index);
            // The last operation is the terminator, whose handler always ends the block.
            const bool last = index + 1 == source.Code.Operations.size();
            if (bil::has(effects, bil::Effect::Leaves))
            {
                target.Out.exit(ExitCode::Recorded, last ? ExitCondition::Always : ExitCondition::Ended, index);
            }
            if (flagsResult != NoRegister)
            {
                host.RestoreFlags(target.Out, *result, flagsResult, index);
            }
            // One that writes guest state may write them: the context has them alone.
            if (bil::has(effects, bil::Effect::WritesState))
            {
                target.Status = {};
            }
            // What the call may have changed is in the context alone from here: a home
            // the convention does not keep, the control registers with the host's values,
            // and all of it where the handler touches guest state.
            for (std::size_t part = 0; part < host.Homes.size(); part++)
            {
                if (leaves(part))
                {
                    target.Held.Home[part] = false;
                }
            }
            if (!last)
            {
                settle(target.Out, host, edge, target.Held, index);
            }
        }

        // The cheapest of its opcode's forms that takes the operation at index, or else the
        // generic form: of those that read a value in an operand's place,
        // Form::ReadsInstead, only with through.
        const Form* choose(const CoverSource& source, std::uint32_t index, const FormTable& forms, bool through, bool imaged)
        {
            const Form* chosen = nullptr;
            for (const Form& form : forms[static_cast<std::size_t>(source.Code.Operations[index].Code)])
            {
                if ((through || form.ReadsInstead == nullptr) && (imaged || !form.Gathers) && (chosen == nullptr || form.Cost < chosen->Cost) && form.Matches(source, index))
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

    const Form FoldedForm{ .Name = "folded into an address", .Cost = 0, .Matches = nullptr, .Expand = nullptr };

    const Form GenericForm{ .Name = "generic", .Cost = GenericCost, .Matches = &matchesAny, .Expand = &expandGeneric, .ConditionsRead = 0, .Left = ConditionLeft::None };

    bool matchesExit(const CoverSource&, std::uint32_t)
    {
        return true;
    }

    std::optional<HostRegister> residentPart(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, bool written, std::uint32_t operation)
    {
        const Host& host = source.Target;
        for (std::size_t part = 0; part < host.Homes.size(); part++)
        {
            const Home& home = host.Homes[part];
            if (target.Edge.Within[part] != Location::Home || home.Offset != offset || home.Size != size)
            {
                continue;
            }
            if (written)
            {
                target.Held.Home[part] = true;
                target.Held.Slot[part] = false;
            }
            else
            {
                bring(target.Out, host, target.Edge, target.Held, part, Location::Home, operation);
            }
            return home.Register;
        }
        return std::nullopt;
    }

    bool controlHome(const CoverSource& source, CoverTarget& target, HostRegister control, std::uint32_t operation)
    {
        const Host& host = source.Target;
        for (std::size_t part = 0; part < host.Homes.size(); part++)
        {
            if (host.Homes[part].Register == control)
            {
                bring(target.Out, host, target.Edge, target.Held, part, Location::Home, operation);
                return true;
            }
        }
        return false;
    }

    namespace
    {
        // Whether an operation accesses the control part's slot by code: the layout has its
        // bytes in that slot alone, and in no array.
        bool accessesControl(const bil::Block& code, const Home& control, const bil::Operation& operation, bil::Opcode opcode)
        {
            if (operation.Code != opcode)
            {
                return false;
            }
            const bil::Slot& slot = code.Layout->slot(static_cast<std::uint32_t>(operation.Immediate));
            return slot.Home.Offset == control.Offset && (bil::bitWidth(slot.DataType) + 7) / 8 == control.Size;
        }

        // Whether an operation changes the control part, or may: a setstate of its slot,
        // a stack's own operation where the part is the stack's top or which entries hold
        // a value, which it writes, and whatever else writes guest state but by a setstate
        // or a setstateat, which write slots that are not the part's.
        bool changesControl(const bil::Block& code, const Home& control, const bil::Operation& operation)
        {
            constexpr std::array Own = { bil::Opcode::SetStateFromTop, bil::Opcode::PushState, bil::Opcode::PopState, bil::Opcode::HoldState };
            const bool own = std::ranges::find(Own, operation.Code) != Own.end();
            if (own)
            {
                const bil::SlotArray* const array = code.Layout->arrayAt(static_cast<std::uint32_t>(operation.Immediate));
                const auto isPart = [&](std::uint32_t slot)
                {
                    return slot != bil::NoSlot && code.Layout->slot(slot).Home.Offset == control.Offset;
                };
                return array == nullptr || isPart(array->Top) || isPart(array->Held);
            }
            const bool writes = bil::has(bil::effects(operation.Code), bil::Effect::WritesState);
            return accessesControl(code, control, operation, bil::Opcode::SetState) || (writes && operation.Code != bil::Opcode::SetState && operation.Code != bil::Opcode::SetStateAt);
        }

        // The number of the host's control register reg is among ControlReach's, or none.
        std::optional<std::size_t> controlNumber(const Host& host, HostRegister reg)
        {
            if (reg == host.VectorControl.Register)
            {
                return 0;
            }
            if (reg == host.FloatControl.Register)
            {
                return 1;
            }
            return std::nullopt;
        }
    }

    void ControlReach::find(const bil::Block& code, const Host& host, std::span<const Marker> markers)
    {
        const std::size_t count = code.Operations.size();
        const std::array<HostRegister, 2> controls = { host.VectorControl.Register, host.FloatControl.Register };
        for (std::size_t number = 0; number < controls.size(); number++)
        {
            std::vector<std::uint32_t>& changes = Changes[number];
            changes.assign(count + 1, 0);
            const auto home = std::ranges::find(host.Homes, controls[number], &Home::Register);
            for (std::size_t index = 0; index < count; index++)
            {
                const bool changed = home != host.Homes.end() && changesControl(code, *home, code.Operations[index]);
                changes[index + 1] = changes[index] + (changed ? 1 : 0);
            }
        }
        Seen.clear();
        for (const Marker& marker : markers)
        {
            if (marker.Hooked || marker.Watched)
            {
                Seen.push_back(marker.At);
            }
        }
        std::ranges::sort(Seen);
    }

    bool isControlAt(const CoverSource& source, HostRegister reg, std::uint32_t value, std::uint32_t index)
    {
        const std::span<const bil::Operation> operations = source.Code.Operations;
        const std::uint8_t number = homeIndex(source.Target, reg);
        if (number == NoHomeIndex)
        {
            return false;
        }
        const Home& control = source.Target.Homes[number];
        if (value >= index || !accessesControl(source.Code, control, operations[value], bil::Opcode::GetState))
        {
            return false;
        }
        const ControlReach* const reach = source.Controls;
        if (const std::optional<std::size_t> found = controlNumber(source.Target, reg); reach != nullptr && found)
        {
            // Nothing changes it after the value, up to the operation; and a marker is
            // before its instruction's first operation: none after the value's
            // instruction, up to the operation's own, is between the two, of which there
            // are none where the operation's instruction is the earlier.
            const std::vector<std::uint32_t>& changes = reach->Changes[*found];
            const auto seenBy = [&](Address at)
            {
                return std::ranges::upper_bound(reach->Seen, at) - reach->Seen.begin();
            };
            return changes[index] == changes[value + 1] && seenBy(operations[index].Source) <= seenBy(operations[value].Source);
        }
        for (std::uint32_t between = value + 1; between < index; between++)
        {
            if (changesControl(source.Code, control, operations[between]))
            {
                return false;
            }
        }
        for (const Marker& marker : source.Markers)
        {
            if ((marker.Hooked || marker.Watched) && marker.At > operations[value].Source && marker.At <= operations[index].Source)
            {
                return false;
            }
        }
        return true;
    }

    std::uint32_t imageFlags(const CoverSource& source, CoverTarget& target, std::uint32_t flags, std::uint32_t operation)
    {
        if (target.ImageOf[flags] == NoRegister)
        {
            target.ImageOf[flags] = target.Out.add(bil::Type::I64);
            source.Target.ImageFlags(target.Out, target.ImageOf[flags], target.RegisterOf[flags], operation);
        }
        return target.ImageOf[flags];
    }

    bool deferBit(const CoverSource& source, CoverTarget& target, const StateBit& written)
    {
        const std::uint32_t offset = written.Offset;
        if (!target.Defers)
        {
            return false;
        }
        // Not a bit of a part with a home, which a form may read where the home is.
        for (const Home& home : source.Target.Homes)
        {
            if (offset >= home.Offset && offset - home.Offset < home.Size)
            {
                return false;
            }
        }
        // A bit written twice with nothing between that may see it: the later value.
        for (StateBit& deferred : target.Deferred)
        {
            if (deferred.Offset == offset && deferred.Bit == written.Bit)
            {
                deferred = written;
                return true;
            }
        }
        target.Deferred.push_back(written);
        return true;
    }

    namespace
    {
        // The parts of guest state with homes that have any of the size bytes at offset
        // are in the context; where those bytes are written, their homes are stale.
        void storeParts(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, bool written, std::uint32_t operation)
        {
            const Host& host = source.Target;
            for (std::size_t part = 0; part < host.Homes.size(); part++)
            {
                const Home& home = host.Homes[part];
                if (home.Offset >= offset + size || offset >= home.Offset + home.Size)
                {
                    continue;
                }
                bring(target.Out, host, target.Edge, target.Held, part, Location::Slot, operation);
                if (written)
                {
                    target.Held.Home[part] = false;
                }
            }
        }
    }

    void writeDeferred(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, std::uint32_t operation)
    {
        // A byte at a time, in the order its first bit was deferred.
        std::vector<StateBit> of;
        while (true)
        {
            const auto first = std::ranges::find_if(target.Deferred, [&](const StateBit& bit)
            {
                return bit.Offset >= offset && bit.Offset - offset < size;
            });
            if (first == target.Deferred.end())
            {
                return;
            }
            const std::uint32_t byte = first->Offset;
            of.clear();
            std::erase_if(target.Deferred, [&](const StateBit& bit)
            {
                if (bit.Offset != byte)
                {
                    return false;
                }
                of.push_back(bit);
                return true;
            });
            storeParts(source, target, byte, 1, true, operation);
            source.Target.WriteBits(target.Out, byte, of, operation);
        }
    }

    void writeDeferred(const CoverSource& source, CoverTarget& target, std::uint32_t operation)
    {
        writeDeferred(source, target, 0, UINT32_MAX, operation);
    }

    void contextPart(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint32_t size, bool written, std::uint32_t operation)
    {
        // What the bytes were to hold, they hold before they are read or written over.
        writeDeferred(source, target, offset, size, operation);
        storeParts(source, target, offset, size, written, operation);
    }

    std::uint32_t statusFlags(const CoverSource& source, CoverTarget& target, std::uint32_t operation)
    {
        if (target.Status.Flags == NoRegister)
        {
            const std::uint32_t flags = target.Out.add(bil::Type::Flags);
            source.Target.LoadStatus(target.Out, target.StatusOffset, flags, operation);
            target.Status = { .Flags = flags, .Stale = false };
        }
        return target.Status.Flags;
    }

    void setStatus(CoverTarget& target, std::uint32_t flags)
    {
        target.Status = { .Flags = flags, .Stale = true };
    }

    void unspecifyStatus(CoverTarget& target)
    {
        target.Status = { .Flags = NoRegister, .Stale = false, .Unspecified = true };
    }

    void storeStatus(const CoverSource& source, CoverTarget& target, std::uint32_t operation)
    {
        if (target.StatusOffset == bil::NoSlot || !target.Status.Stale)
        {
            return;
        }
        source.Target.StoreStatus(target.Out, target.StatusOffset, target.Status.Flags, operation);
        target.Status.Stale = false;
    }

    namespace
    {
        // The status flags in the host's, for a block linked to this one, or one an
        // indirect branch reaches: read whole by the exit.
        void leaveStatus(const CoverSource& source, CoverTarget& target, std::uint32_t operation)
        {
            if (target.StatusOffset == bil::NoSlot || target.Status.Unspecified)
            {
                return;
            }
            target.Out.needing(statusFlags(source, target, operation), source.Target.LeaveFlags, 0, {}, operation);
        }
    }

    void exitLinked(const CoverSource& source, std::uint32_t index, CoverTarget& target, Address to)
    {
        // Where the exit is jumped over, the block goes on with guest state where it
        // was before the way out brought it elsewhere.
        const Residence before = target.Held;
        const StatusHeld status = target.Status;
        bring(target.Out, source.Target, target.Edge, target.Held, target.Edge.Linked, index);
        leaveStatus(source, target, index);
        target.Out.exit(ExitCode::Linked, ExitCondition::Always, index, to);
        target.Held = before;
        target.Status = status;
    }

    void expandLinkedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        exitLinked(source, index, target, static_cast<Address>(source.Code.Operations[index].Immediate));
    }

    void expandLinkedCall(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        const bil::Operation& operation = source.Code.Operations[index];
        const auto to = static_cast<Address>(operation.Immediate);
        if (!target.Calls || to == operation.Auxiliary)
        {
            exitLinked(source, index, target, to);
            return;
        }
        bring(target.Out, source.Target, target.Edge, target.Held, target.Edge.Linked, index);
        leaveStatus(source, target, index);
        target.Out.exit(ExitCode::Call, ExitCondition::Always, index, to, operation.Auxiliary);
    }

    namespace
    {
        // The address, the i32 operand 0, in the host's exit target register, and guest
        // state where the boundary has it at a linked exit, then the exit of code.
        void exitComputed(const CoverSource& source, std::uint32_t index, CoverTarget& target, ExitCode code, Address returns)
        {
            const Host& host = source.Target;
            // Before the homes are loaded: until then one may hold a register of the block's.
            const std::uint32_t address = target.RegisterOf[source.Code.Operations[index].Operands[0]];
            // The status flags in a register before the target is: loading them writes one.
            if (target.StatusOffset != bil::NoSlot && !target.Status.Unspecified)
            {
                statusFlags(source, target, index);
            }
            target.Out.copy(hostOperand(host.ExitTarget, Access::Write), virtualOperand(address, Access::Read), index);
            bring(target.Out, host, target.Edge, target.Held, target.Edge.Linked, index);
            leaveStatus(source, target, index);
            target.Out.exit(code, ExitCondition::Always, index, 0, returns);
        }
    }

    void expandIndirectExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        exitComputed(source, index, target, ExitCode::Indirect, 0);
    }

    void expandIndirectCall(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        const bil::Operation& operation = source.Code.Operations[index];
        exitComputed(source, index, target, target.Calls ? ExitCode::CallIndirect : ExitCode::Indirect, target.Calls ? static_cast<Address>(operation.Auxiliary) : 0);
    }

    void expandReturn(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        exitComputed(source, index, target, target.Calls ? ExitCode::Return : ExitCode::Indirect, 0);
    }

    namespace
    {
        // Before a way out through the dispatcher: the status stored, or with
        // LeftStatus, where it is stale, left in the host's flags for the stubs' leave,
        // read whole after the moves to the context, which leave the flags. Whether it
        // is left.
        bool leaveForDispatcher(const CoverSource& source, CoverTarget& target, std::uint32_t operation)
        {
            const bool left = target.LeftStatus && target.StatusOffset != bil::NoSlot && target.Status.Stale;
            if (!left)
            {
                storeStatus(source, target, operation);
            }
            bring(target.Out, source.Target, target.Edge, target.Held, target.Edge.Dispatched, operation);
            if (left)
            {
                target.Out.needing(target.Status.Flags, source.Target.LeaveFlags, 0, {}, operation);
            }
            return left;
        }
    }

    void expandDispatchedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        const bool left = leaveForDispatcher(source, target, index);
        target.Out.exit(ExitCode::Dispatched, ExitCondition::Always, index, static_cast<Address>(source.Code.Operations[index].Immediate), 0, left);
    }

    void exitStopping(const CoverSource& source, std::uint32_t index, CoverTarget& target, StopReason reason, FaultKind fault)
    {
        const Residence before = target.Held;
        const StatusHeld status = target.Status;
        const bool left = leaveForDispatcher(source, target, index);
        target.Held = before;
        target.Status = status;
        target.Out.stop({ .Reason = reason, .Fault = fault, .Source = source.Code.Operations[index].Source }, index, left);
    }

    void expandStop(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        // As the interpreter's handler records it: a stop that is no fault has the first
        // of the faults' kinds.
        exitStopping(source, index, target, static_cast<StopReason>(source.Code.Operations[index].Immediate), FaultKind::AccessViolation);
    }

    std::expected<Covered, Failure> cover(const CoverSource& given, std::span<const Marker> markers, const Boundary& boundary, const FormTable& forms, bool demanded, bool deferred, bool immediates, bool fused, bool calls, bool found, bool addresses, bool marks, bool indexed, bool absolute, bool shared, bool updates, bool merged, bool reused, bool through, bool advanced, bool divided, bool imaged, bool leftStatus, bool chained)
    {
        // With the markers, for the forms that ask what may change guest state between
        // two operations.
        thread_local ControlReach s_Controls;
        s_Controls.find(given.Code, given.Target, markers);
        const CoverSource source{ .Code = given.Code, .Prepared = given.Prepared, .Target = given.Target, .Markers = markers, .Controls = &s_Controls };
        const std::size_t count = source.Code.Operations.size();
        if (source.Prepared.Instructions.size() != count)
        {
            return std::unexpected(Failure{ .Stage = "cover", .Operation = NoOperation, .Form = {}, .Reason = std::format("{} operations prepared, of {}", source.Prepared.Instructions.size(), count) });
        }
        Covered covered{ .Code = { .Start = source.Code.Start, .Registers = {}, .Instructions = {}, .Markers = {}, .Calls = {}, .Stops = {}, .Truths = {}, .LabelCount = 0 }, .GenericForms = 0, .GenericOperations = {}, .Vendor = false, .Forms = {} };
        // Each marker once, in order. Over BLACK's blocks, an instruction each for nine in
        // ten operations and two for each marker, and at most a register each: so that the
        // block seldom grows, which copies every instruction made.
        covered.Code.Markers.reserve(markers.size());
        covered.Code.Instructions.reserve(count + 2 * markers.size());
        covered.Code.Registers.reserve(count);
        Builder out(covered.Code);
        // Kept from block to block, as the controls are.
        thread_local std::vector<std::uint32_t> s_RegisterOf;
        thread_local std::vector<FlagRead> s_ConditionOf;
        thread_local std::vector<std::uint32_t> s_ImageOf;
        std::vector<std::uint32_t>& registerOf = s_RegisterOf;
        std::vector<FlagRead>& conditionOf = s_ConditionOf;
        std::vector<std::uint32_t>& imageOf = s_ImageOf;
        registerOf.assign(count, NoRegister);
        conditionOf.assign(count, FlagRead{});
        imageOf.assign(count, NoRegister);
        // Every operation's form, then what the forms need of one another's values: a
        // form is chosen by the source alone, so the demand is of forms that stand.
        std::vector<const Form*> chosen(count, nullptr);
        for (std::uint32_t index = 0; index < count; index++)
        {
            chosen[index] = choose(source, index, forms, through, imaged && source.Target.ImageFlags != nullptr);
            if (chosen[index] == nullptr)
            {
                return std::unexpected(Failure{ .Stage = "cover", .Operation = index, .Form = {}, .Reason = "no form takes the operation" });
            }
        }
        // Kept from block to block, as the controls are.
        thread_local Demand s_Wanted;
        demand(source, chosen, s_Wanted, !demanded, immediates, addresses, marks, indexed, absolute, updates, fused, merged, advanced, divided, imaged);
        const Demand& wanted = s_Wanted;
        if (wanted.Unplanned)
        {
            return std::unexpected(Failure{ .Stage = UnplannedMarks, .Operation = NoOperation, .Form = {}, .Reason = "a store cannot mark the span planned for it" });
        }
        std::vector<Landing> landings;
        Residence held = entered(boundary);
        std::vector<StateBit> deferring;
        // The guest's status flags, where the layout has them: in the host's flags as the
        // block is entered.
        StatusHeld status;
        std::uint32_t statusOffset = bil::NoSlot;
        const Host& host = source.Target;
        for (std::uint32_t slot = 0; slot < source.Code.Layout->size(); slot++)
        {
            if (source.Code.Layout->slot(slot).DataType == bil::Type::Flags)
            {
                statusOffset = source.Code.Layout->slot(slot).Home.Offset;
                const std::uint32_t entered = out.add(bil::Type::Flags);
                out.leaving(entered, host.EnterFlags, 0, {});
                status = { .Flags = entered, .Stale = true };
            }
        }
        CoverTarget target{ .Out = out, .RegisterOf = registerOf, .ConditionOf = conditionOf, .ImageOf = imageOf, .Wanted = wanted, .Landings = landings, .Edge = boundary, .Held = held, .Deferred = deferring, .Defers = deferred, .Immediates = immediates, .Reuses = reused, .Fuses = fused, .Calls = calls, .Found = found, .LeftStatus = leftStatus, .Marks = marks, .Status = status, .StatusOffset = statusOffset };
        settle(out, host, boundary, held);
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
                    writeDeferred(source, target, NoOperation);
                    storeStatus(source, target, NoOperation);
                    bring(out, host, boundary, held, boundary.Seen);
                }
                out.marker(marker);
                // What sees the instruction may change guest state, and leaves it where
                // it found it: the context's copies are stale, and its status flags are
                // the guest's.
                if (seen)
                {
                    held = entered(boundary);
                    settle(out, host, boundary, held);
                    status = {};
                }
            }
        };
        // The block's last store of an i1 state, after which no bit is deferred: the bits
        // deferred are written right after it, so that the and and or that write them stand
        // before what the block computes last, the flags its branch reads among it.
        std::uint32_t lastBit = NoOperation;
        for (std::uint32_t index = 0; index < count; index++)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            if (operation.Code == bil::Opcode::SetState && source.Code.Layout->slot(operation.Immediate).DataType == bil::Type::I1)
            {
                lastBit = index;
            }
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            // Before the terminator, every instruction left: nothing follows it.
            const Form* form = chosen[index];
            // What may see the context or leave the block finds every deferred bit
            // written: a handler, an access to the guest's memory, which may fault, and
            // what may leave. A form that reads or writes the context's bytes has the
            // bits of those written, by contextPart; any other only computes.
            const bil::Effects effects = bil::effects(source.Code.Operations[index].Code);
            if (form == &GenericForm || bil::has(effects, bil::Effect::Leaves) || bil::has(effects, bil::Effect::AccessesMemory))
            {
                writeDeferred(source, target, index);
            }
            // Before the terminator, every instruction left: nothing follows it.
            mark(index + 1 == count ? UINT32_MAX : source.Code.Operations[index].Source);
            // A flagsof an update's instruction leaves: that instruction, its store's, here,
            // where all it reads is; it accesses the guest's memory. Its store has none
            // where it is.
            if (const std::uint32_t updated = wanted.UpdateAt[index]; updated != Demand::NoFold)
            {
                writeDeferred(source, target, index);
                chosen[updated]->Expand(source, updated, target);
                continue;
            }
            if (wanted.Updates[index].Flags != Demand::NoFold)
            {
                continue;
            }
            // What an access folds into its address has no instruction of its own.
            if (wanted.Folded[index])
            {
                continue;
            }
            form->Expand(source, index, target);
            // Flags whose bits are packed, read whole where they are made.
            if (wanted.Imaged[index] && registerOf[index] != NoRegister)
            {
                imageFlags(source, target, index, index);
            }
            if (index == lastBit)
            {
                writeDeferred(source, target, index);
            }
            covered.Vendor = covered.Vendor || form->Vendor;
            if (form == &GenericForm)
            {
                covered.GenericForms++;
                covered.GenericOperations.push_back(index);
            }
        }
        if (!deferring.empty())
        {
            return std::unexpected(Failure{ .Stage = "cover", .Operation = NoOperation, .Form = {}, .Reason = std::format("{} bits of guest state deferred past the block's end", deferring.size()) });
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            if (wanted.Folded[index])
            {
                chosen[index] = &FoldedForm;
            }
        }
        covered.Forms = std::move(chosen);
        // Lazy, EIP is guest state as any other, stored only where something reads it: at
        // the marker of an instruction that is seen or that calls a handler before the
        // next one.
        if (boundary.Lazy)
        {
            Marker* last = nullptr;
            for (const Instruction& instruction : covered.Code.Instructions)
            {
                if (instruction.Kind == InstructionKind::Marker)
                {
                    last = &covered.Code.Markers[instruction.Detail];
                    last->Stored = last->Hooked || last->Watched;
                }
                else if (instruction.Kind == InstructionKind::Call && last != nullptr)
                {
                    last->Stored = true;
                }
            }
        }
        // Where the forms' accesses to the guest's memory go on if they fault, after the
        // terminator: the state is brought to the context there, from where it is at the
        // accesses, as where the block leaves through the dispatcher, and the fault is
        // the thread's stop.
        // Where guest state is brought to where a linked exit has it, the stubs' exit
        // stores it: from the host's flags, too, where they are the status, as found.
        // Where that moves no more parts than bringing it all to the context does: a
        // form that took homes for its own instructions left their values in the
        // context, and they are loaded back, rather than every other home stored.
        const auto moved = [&](const Residence& held, std::span<const Location> to)
        {
            std::bitset<HomeLimit> parts;
            for (std::size_t part = 0; part < to.size(); part++)
            {
                parts[part] = to[part] == Location::Home ? !held.Home[part] : !held.Slot[part];
            }
            return parts;
        };
        // How each landing leaves, and the parts it moves.
        constexpr std::size_t NoLanding = ~std::size_t{ 0 };

        struct Plan
        {
            bool Faulted = false;
            std::bitset<HomeLimit> Moved;
            // The landing it goes on into, after the moves that one does not make: NoLanding
            // where it leaves itself.
            std::size_t Next = NoLanding;
            bool Followed = false;
        };

        thread_local std::vector<Plan> s_Plans;
        std::vector<Plan>& plans = s_Plans;
        plans.assign(landings.size(), {});
        for (std::size_t i = 0; i < landings.size(); i++)
        {
            const Landing& landing = landings[i];
            const std::bitset<HomeLimit> linked = moved(landing.Held, boundary.Linked);
            const std::bitset<HomeLimit> dispatched = moved(landing.Held, boundary.Dispatched);
            plans[i].Faulted = shared && (!landing.Status.Stale || found) && linked.count() <= dispatched.count();
            plans[i].Moved = plans[i].Faulted ? linked : dispatched;
        }
        // Chained: a landing whose moves are another's and more makes only the more, and
        // goes on into that one, which leaves as it would, where they leave alike and the
        // status is the same at both, or the host's flags as found. Each goes on into the
        // one of the most moves it can, which no other goes on into, and that one makes
        // some: one that makes none has no code of its own to go on into.
        if (chained)
        {
            const auto alike = [&](std::size_t from, std::size_t into)
            {
                const StatusHeld& a = landings[from].Status;
                const StatusHeld& b = landings[into].Status;
                const bool status = a.Stale == b.Stale && (!a.Stale || plans[from].Faulted || found || a.Flags == b.Flags);
                return plans[from].Faulted == plans[into].Faulted && status;
            };
            for (std::size_t from = 0; from < landings.size(); from++)
            {
                std::size_t best = NoLanding;
                for (std::size_t into = 0; into < landings.size(); into++)
                {
                    const std::bitset<HomeLimit>& inner = plans[into].Moved;
                    const bool within = into != from && !plans[into].Followed && inner.any() && (inner & ~plans[from].Moved).none() && inner.count() < plans[from].Moved.count();
                    if (within && alike(from, into) && (best == NoLanding || inner.count() > plans[best].Moved.count()))
                    {
                        best = into;
                    }
                }
                if (best != NoLanding)
                {
                    plans[from].Next = best;
                    plans[best].Followed = true;
                }
            }
        }
        const auto leaveFrom = [&](Landing& landing, const Plan& plan)
        {
            if (plan.Faulted)
            {
                bring(out, host, boundary, landing.Held, boundary.Linked);
                out.exit(ExitCode::Faulted, ExitCondition::Always, NoOperation, landing.Status.Stale ? 1u : 0u);
                return;
            }
            // The status flags are the landing's own: where every access that goes there
            // has them standing, the host's flags are them, and Settle restores them
            // where one has not. Found, the host's flags as the access left them. Left,
            // they stay there for the stubs' leave, read whole after the moves, which
            // leave the flags.
            const bool left = landing.Status.Stale && leftStatus;
            std::uint32_t flags = landing.Status.Flags;
            if (landing.Status.Stale && found)
            {
                flags = out.add(bil::Type::Flags);
                out.leaving(flags, host.EnterFlags, 0, {});
            }
            if (landing.Status.Stale && !left)
            {
                host.StoreStatus(out, statusOffset, flags, NoOperation);
            }
            bring(out, host, boundary, landing.Held, boundary.Dispatched);
            if (left)
            {
                out.needing(flags, host.LeaveFlags, 0, {});
            }
            out.exit(ExitCode::Stopped, ExitCondition::Always, NoOperation, 0, 0, left);
        };
        // Each chain from its first landing, in the landings' order: moves leave the
        // flags, so the one that leaves finds them as the first found them.
        for (std::size_t head = 0; head < landings.size(); head++)
        {
            if (plans[head].Followed)
            {
                continue;
            }
            for (std::size_t at = head; at != NoLanding; at = plans[at].Next)
            {
                Landing& landing = landings[at];
                out.bind(landing.Label);
                const std::size_t next = plans[at].Next;
                if (next == NoLanding)
                {
                    leaveFrom(landing, plans[at]);
                    break;
                }
                std::span<const Location> to = plans[at].Faulted ? boundary.Linked : boundary.Dispatched;
                Residence held = landing.Held;
                for (std::size_t part = 0; part < to.size(); part++)
                {
                    if (plans[next].Moved[part])
                    {
                        (to[part] == Location::Home ? held.Home : held.Slot)[part] = true;
                    }
                }
                bring(out, host, boundary, held, to);
            }
        }
        return covered;
    }
}
