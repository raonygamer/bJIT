#include "lower/Cover.hpp"

#include <algorithm>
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
            // The guest's stack is among what a call changes: the host's convention has
            // the host's stack empty at every call, so a handler finds it in the context.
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

        // Whether the operation at index has a role on the host's stack: only a form
        // that is in place takes it then, and such a form takes no other.
        bool isOnStack(const CoverSource& source, std::uint32_t index)
        {
            return source.Stack != nullptr && source.Stack->Of[index] != NoStackRole;
        }

        // The cheapest of its opcode's forms that takes the operation at index, or else the
        // generic form. Of an operation on the host's stack, the cheapest that is in
        // place, or none: its handler would find the stack in the context.
        const Form* choose(const CoverSource& source, std::uint32_t index, const FormTable& forms)
        {
            const bool placed = isOnStack(source, index);
            const Form* chosen = nullptr;
            for (const Form& form : forms[static_cast<std::size_t>(source.Code.Operations[index].Code)])
            {
                if (form.InPlace == placed && (chosen == nullptr || form.Cost < chosen->Cost) && form.Matches(source, index))
                {
                    chosen = &form;
                }
            }
            if (chosen == nullptr && !placed && GenericForm.Matches(source, index))
            {
                chosen = &GenericForm;
            }
            return chosen;
        }
    }

    bool takesInPlace(const CoverSource& given, const StackCover& cover, const FormTable& forms)
    {
        const CoverSource source{ .Code = given.Code, .Prepared = given.Prepared, .Target = given.Target, .Markers = given.Markers, .Stack = &cover };
        if (cover.Of.size() != source.Code.Operations.size())
        {
            return false;
        }
        for (std::uint32_t index = 0; index < cover.Of.size(); index++)
        {
            if (isOnStack(source, index) && choose(source, index, forms) == nullptr)
            {
                return false;
            }
        }
        return true;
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

    bool isControlAt(const CoverSource& source, HostRegister reg, std::uint32_t value, std::uint32_t index)
    {
        const std::span<const bil::Operation> operations = source.Code.Operations;
        const auto home = std::ranges::find(source.Target.Homes, reg, &Home::Register);
        if (home == source.Target.Homes.end())
        {
            return false;
        }
        const Home& control = *home;
        const auto accesses = [&](const bil::Operation& operation, bil::Opcode code)
        {
            if (operation.Code != code)
            {
                return false;
            }
            const bil::Slot& slot = source.Code.Layout->slot(static_cast<std::uint32_t>(operation.Immediate));
            return slot.Home.Offset == control.Offset && (bil::bitWidth(slot.DataType) + 7) / 8 == control.Size;
        };
        if (value >= index || !accesses(operations[value], bil::Opcode::GetState))
        {
            return false;
        }
        // A stack's own operation writes its array, its top and which entries hold a
        // value: the part where one of those two slots is its.
        const auto isOwn = [](bil::Opcode code)
        {
            constexpr std::array Own = { bil::Opcode::SetStateFromTop, bil::Opcode::PushState, bil::Opcode::PopState, bil::Opcode::HoldState };
            return std::ranges::find(Own, code) != Own.end();
        };
        const auto movesPart = [&](const bil::Operation& operation)
        {
            if (!isOwn(operation.Code))
            {
                return false;
            }
            const bil::SlotArray* const array = source.Code.Layout->arrayAt(static_cast<std::uint32_t>(operation.Immediate));
            const auto isPart = [&](std::uint32_t slot)
            {
                return slot != bil::NoSlot && source.Code.Layout->slot(slot).Home.Offset == control.Offset;
            };
            return array == nullptr || isPart(array->Top) || isPart(array->Held);
        };
        for (std::uint32_t between = value + 1; between < index; between++)
        {
            // A write of the part's bytes is a setstate of its slot: the layout has them
            // in no other, and in no array. Whatever else writes guest state may.
            const bil::Opcode code = operations[between].Code;
            const bool writes = bil::has(bil::effects(code), bil::Effect::WritesState);
            if (accesses(operations[between], bil::Opcode::SetState) || movesPart(operations[between]) || (writes && !isOwn(code) && code != bil::Opcode::SetState && code != bil::Opcode::SetStateAt))
            {
                return false;
            }
        }
        // A marker is before its instruction's first operation: one after the value's
        // instruction, up to the operation's own, is between the two.
        for (const Marker& marker : source.Markers)
        {
            if ((marker.Hooked || marker.Watched) && marker.At > operations[value].Source && marker.At <= operations[index].Source)
            {
                return false;
            }
        }
        return true;
    }

    bool deferBit(const CoverSource& source, CoverTarget& target, std::uint32_t offset, std::uint8_t bit, std::uint32_t value)
    {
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
            if (deferred.Offset == offset && deferred.Bit == bit)
            {
                deferred.Value = value;
                return true;
            }
        }
        target.Deferred.push_back({ .Offset = offset, .Bit = bit, .Value = value });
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
            if (target.StatusOffset == bil::NoSlot)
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
        target.Out.last().StackDepth = depthOf(source.Target, target.Held);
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
        target.Out.last().StackDepth = depthOf(source.Target, target.Held);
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
            if (target.StatusOffset != bil::NoSlot)
            {
                statusFlags(source, target, index);
            }
            target.Out.copy(hostOperand(host.ExitTarget, Access::Write), virtualOperand(address, Access::Read), index);
            bring(target.Out, host, target.Edge, target.Held, target.Edge.Computed, index);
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

    void expandDispatchedExit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        storeStatus(source, target, index);
        bring(target.Out, source.Target, target.Edge, target.Held, target.Edge.Dispatched, index);
        target.Out.exit(ExitCode::Dispatched, ExitCondition::Always, index, static_cast<Address>(source.Code.Operations[index].Immediate));
    }

    void exitStopping(const CoverSource& source, std::uint32_t index, CoverTarget& target, StopReason reason, FaultKind fault)
    {
        const Residence before = target.Held;
        const StatusHeld status = target.Status;
        storeStatus(source, target, index);
        bring(target.Out, source.Target, target.Edge, target.Held, target.Edge.Dispatched, index);
        target.Held = before;
        target.Status = status;
        target.Out.stop({ .Reason = reason, .Fault = fault, .Source = source.Code.Operations[index].Source }, index);
    }

    void expandStop(const CoverSource& source, std::uint32_t index, CoverTarget& target)
    {
        // As the interpreter's handler records it: a stop that is no fault has the first
        // of the faults' kinds.
        exitStopping(source, index, target, static_cast<StopReason>(source.Code.Operations[index].Immediate), FaultKind::AccessViolation);
    }

    std::expected<Covered, Failure> cover(const CoverSource& given, std::span<const Marker> markers, const Boundary& boundary, const FormTable& forms, bool demanded, bool deferred, bool immediates, bool fused, bool calls, bool found, bool addresses, bool marks, bool indexed, bool absolute, bool shared)
    {
        // With the markers, for the forms that ask what may change guest state between
        // two operations.
        const CoverSource source{ .Code = given.Code, .Prepared = given.Prepared, .Target = given.Target, .Markers = markers, .Stack = given.Stack };
        const std::size_t count = source.Code.Operations.size();
        if (source.Prepared.Instructions.size() != count)
        {
            return std::unexpected(Failure{ .Stage = "cover", .Operation = NoOperation, .Form = {}, .Reason = std::format("{} operations prepared, of {}", source.Prepared.Instructions.size(), count) });
        }
        if (source.Stack != nullptr && source.Stack->Of.size() != count)
        {
            return std::unexpected(Failure{ .Stage = "cover", .Operation = NoOperation, .Form = {}, .Reason = std::format("{} operations have a role on the stack, of {}", source.Stack->Of.size(), count) });
        }
        Covered covered{ .Code = { .Start = source.Code.Start, .Registers = {}, .Instructions = {}, .Markers = {}, .Calls = {}, .Stops = {}, .Truths = {}, .LabelCount = 0 }, .GenericForms = 0, .GenericOperations = {}, .Vendor = false, .Forms = {} };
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
        const Demand wanted = demand(source, chosen, !demanded, immediates, addresses, marks, indexed, absolute);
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
        CoverTarget target{ .Out = out, .RegisterOf = registerOf, .ConditionOf = conditionOf, .Wanted = wanted, .Landings = landings, .Edge = boundary, .Held = held, .Deferred = deferring, .Defers = deferred, .Immediates = immediates, .Fuses = fused, .Calls = calls, .Found = found, .Marks = marks, .Status = status, .StatusOffset = statusOffset };
        // A block that reaches entries below those the host's stack holds as it is entered
        // has them all stored, then as many as it reaches loaded: the x87 pushes only on
        // top.
        if (boundary.Depth > boundary.EntryDepth)
        {
            for (std::size_t part = 0; part < host.Homes.size(); part++)
            {
                if (host.Homes[part].Register.Class == RegisterClass::FloatStack && held.Home[part])
                {
                    bring(out, host, boundary, held, part, Location::Slot);
                }
            }
            held.Depth = boundary.Depth;
        }
        settle(out, host, boundary, held);
        const bil::SlotArray* const stack = stackOf(source.Code, host);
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
                // the guest's. The guest's stack, which host code finds in the context,
                // stays there until the block brings it back.
                if (seen)
                {
                    const std::uint8_t depth = held.Depth;
                    held = entered(boundary);
                    held.Depth = depth;
                    for (std::size_t part = 0; part < host.Homes.size(); part++)
                    {
                        if (boundary.Moved[part])
                        {
                            held.Home[part] = boundary.Seen[part] == Location::Home;
                            held.Slot[part] = boundary.Seen[part] == Location::Slot;
                        }
                    }
                    settle(out, host, boundary, held);
                    status = {};
                }
            }
        };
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
            // What an access folds into its address has no instruction of its own.
            if (wanted.Folded[index])
            {
                continue;
            }
            form->Expand(source, index, target);
            // What the host's stack holds of the guest's follows its pushes and pops there.
            const bil::Operation& operation = source.Code.Operations[index];
            if (stack != nullptr && namesStack(operation, *stack))
            {
                if (operation.Code == bil::Opcode::PushState)
                {
                    held.Depth++;
                }
                else if (operation.Code == bil::Opcode::PopState)
                {
                    held.Depth = static_cast<std::uint8_t>(held.Depth - std::min<std::uint32_t>(held.Depth, operation.Auxiliary));
                }
                else if (operation.Code == bil::Opcode::HoldState)
                {
                    held.Depth = 0;
                }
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
        // Where guest state is at the access as a linked exit has it, the stubs' exit
        // stores it: from the host's flags, too, where they are the status, as found.
        // The guest's entries the host's stack holds there are stored by the stubs' exit
        // of that depth.
        const auto linked = [&](const Residence& held)
        {
            for (std::size_t part = 0; part < boundary.Linked.size(); part++)
            {
                if (boundary.Linked[part] == Location::Home ? !held.Home[part] : !held.Slot[part])
                {
                    return false;
                }
            }
            return true;
        };
        for (Landing& landing : landings)
        {
            out.bind(landing.Label);
            if (shared && linked(landing.Held) && (!landing.Status.Stale || found))
            {
                out.exit(ExitCode::Faulted, ExitCondition::Always, NoOperation, landing.Status.Stale ? 1u : 0u);
                out.last().StackDepth = depthOf(host, landing.Held);
                continue;
            }
            // The status flags are the landing's own: where every access that goes there
            // has them standing, the host's flags are them, and Settle restores them
            // where one has not. Found, the host's flags as the access left them.
            if (landing.Status.Stale)
            {
                std::uint32_t flags = landing.Status.Flags;
                if (found)
                {
                    flags = out.add(bil::Type::Flags);
                    out.leaving(flags, host.EnterFlags, 0, {});
                }
                host.StoreStatus(out, statusOffset, flags, NoOperation);
            }
            bring(out, host, boundary, landing.Held, boundary.Dispatched);
            out.exit(ExitCode::Stopped, ExitCondition::Always);
        }
        return covered;
    }
}
