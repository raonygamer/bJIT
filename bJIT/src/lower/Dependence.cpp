#include "lower/Dependence.hpp"

#include <algorithm>
#include <cstddef>

namespace bjit::lower
{
    namespace
    {
        constexpr std::uint32_t NoGroup = UINT32_MAX;

        // What has touched a place so far: the group that last wrote it, and those that
        // have read it since.
        struct Use
        {
            std::uint32_t Writer = NoGroup;
            std::vector<std::uint32_t> Readers;
        };

        // Bytes of the thread's context that an instruction named, and their use.
        struct ContextUse
        {
            std::int32_t Offset = 0;
            std::uint8_t Size = 0;
            Use Touched;
        };

        // The places the groups touch, as the block is walked.
        struct Progress
        {
            // By a virtual register's number: the flags registers among them.
            std::vector<Use> Registers;
            std::vector<ContextUse> Context;
            // By a home's number among the host's: the registers that are places.
            std::vector<Use> Homes;
            // All memory but the context's: the guest's, and the host's own.
            Use Elsewhere;
            // Guest state as a fault would leave it: read by what writes memory, written
            // by an access that may fault.
            Use Committed;
            // Written by an ordering point, read by every group.
            Use Everything;
        };

        // The dependencies of the group being walked, and what it is to do to the places
        // once all of its instructions have been seen: a group's own instructions do not
        // order one another.
        struct Group
        {
            std::uint32_t Number = 0;
            std::vector<std::uint32_t>& Earlier;
            std::vector<Use*> Read;
            std::vector<Use*> Written;
        };

        void dependOn(Group& group, std::uint32_t earlier)
        {
            if (earlier != NoGroup && earlier != group.Number)
            {
                group.Earlier.push_back(earlier);
            }
        }

        void read(Group& group, Use& place)
        {
            dependOn(group, place.Writer);
            group.Read.push_back(&place);
        }

        void write(Group& group, Use& place)
        {
            dependOn(group, place.Writer);
            for (const std::uint32_t reader : place.Readers)
            {
                dependOn(group, reader);
            }
            group.Written.push_back(&place);
        }

        void touch(Group& group, Use& place, Access access)
        {
            if (reads(access))
            {
                read(group, place);
            }
            if (writes(access))
            {
                write(group, place);
            }
        }

        // The context's bytes an instruction names, with the use of every span of them
        // named before that shares a byte.
        void touchContext(Group& group, Progress& progress, const Memory& memory, Access access)
        {
            const std::int64_t first = memory.Displacement;
            const std::int64_t last = first + memory.Size;
            std::size_t own = progress.Context.size();
            for (std::size_t index = 0; index < progress.Context.size(); index++)
            {
                ContextUse& named = progress.Context[index];
                if (named.Offset == memory.Displacement && named.Size == memory.Size)
                {
                    own = index;
                }
                else if (named.Offset < last && first < std::int64_t{ named.Offset } + named.Size)
                {
                    // Another span's use orders this one, and stays its own.
                    if (reads(access))
                    {
                        dependOn(group, named.Touched.Writer);
                    }
                    if (writes(access))
                    {
                        dependOn(group, named.Touched.Writer);
                        for (const std::uint32_t reader : named.Touched.Readers)
                        {
                            dependOn(group, reader);
                        }
                    }
                }
            }
            if (own == progress.Context.size())
            {
                progress.Context.push_back({ .Offset = memory.Displacement, .Size = memory.Size, .Touched = {} });
            }
            touch(group, progress.Context[own].Touched, access);
        }

        // Whether a copy of a register of this class does no more than move what the
        // register holds: one of the flags, or of a control register, changes what the
        // instructions after it do.
        constexpr bool isStorage(RegisterClass held) noexcept
        {
            return held == RegisterClass::General || held == RegisterClass::Vector;
        }

        // The number of the home that reg is, where it is one that is a place: the
        // homes' count otherwise.
        std::size_t homeOf(const Host& host, HostRegister reg)
        {
            for (std::size_t index = 0; isStorage(reg.Class) && index < host.Homes.size(); index++)
            {
                if (host.Homes[index].Register == reg)
                {
                    return index;
                }
            }
            return host.Homes.size();
        }

        bool isOrderingPoint(const Instruction& instruction, const Host& host)
        {
            if (instruction.Kind != InstructionKind::Host && instruction.Kind != InstructionKind::Copy)
            {
                return true;
            }
            for (std::uint32_t index = 0; index < instruction.OperandCount; index++)
            {
                const Operand& operand = instruction.Operands[index];
                // A register of the host's own is no place a group is known to touch, but
                // a home that only holds its part of guest state, and the context's,
                // which no instruction of a block writes.
                bool hostBase = false;
                if (operand.Kind == OperandKind::Memory)
                {
                    forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                    {
                        hostBase = hostBase || (!address.Virtual && address.Host != host.Context);
                    });
                }
                const bool hostOwn = operand.Kind == OperandKind::Host && homeOf(host, operand.Host) == host.Homes.size();
                if (operand.Kind == OperandKind::Label || hostOwn || operand.Kind == OperandKind::Slot || hostBase)
                {
                    return true;
                }
            }
            return false;
        }

        void touchInstruction(Group& group, Progress& progress, const Instruction& instruction, const Host& host)
        {
            // Guest state is the context's bytes, the guest's memory and what the homes
            // hold: memory that is neither is not told apart from them.
            bool writesMemory = false;
            for (std::uint32_t index = 0; index < instruction.OperandCount; index++)
            {
                const Operand& operand = instruction.Operands[index];
                if (operand.Kind == OperandKind::Virtual)
                {
                    touch(group, progress.Registers[operand.Virtual], operand.Access);
                }
                else if (operand.Kind == OperandKind::Host)
                {
                    touch(group, progress.Homes[homeOf(host, operand.Host)], operand.Access);
                    writesMemory = writesMemory || writes(operand.Access);
                }
                else if (operand.Kind == OperandKind::Memory)
                {
                    const Memory& memory = operand.Memory;
                    if (memory.Guest || memory.Base.Virtual)
                    {
                        forEachAddressing(memory, [&](const AddressRegister& address)
                        {
                            if (address.Virtual)
                            {
                                read(group, progress.Registers[address.Number]);
                            }
                        });
                        touch(group, progress.Elsewhere, operand.Access);
                    }
                    else
                    {
                        touchContext(group, progress, memory, operand.Access);
                    }
                    writesMemory = writesMemory || writes(operand.Access);
                }
            }
            if (instruction.FlagsRead != NoRegister)
            {
                read(group, progress.Registers[instruction.FlagsRead]);
            }
            if (instruction.FlagsWritten != NoRegister)
            {
                write(group, progress.Registers[instruction.FlagsWritten]);
            }
            if (instruction.Landing != NoLabel)
            {
                write(group, progress.Committed);
            }
            else if (writesMemory)
            {
                read(group, progress.Committed);
            }
        }

        // Whether each instruction starts a group: all but those that stay with the
        // instruction before them, for the flags it left.
        std::vector<bool> groupStarts(const Block& block, const Host& target)
        {
            const std::size_t count = block.Instructions.size();
            std::vector<bool> starts(count, true);
            // The last instruction that wrote the flags, with no ordering point since.
            std::size_t writer = count;
            for (std::size_t index = 0; index < count; index++)
            {
                const Instruction& instruction = block.Instructions[index];
                const bool host = instruction.Kind == InstructionKind::Host;
                const FlagEffect flags = host ? target.Instructions[instruction.Code].Flags : FlagEffect::Leaves;
                // An ordering point that reads them stays with their writer too, and
                // makes the group one.
                if (readsFlags(flags) && instruction.FlagsRead == NoRegister && writer != count)
                {
                    std::fill(starts.begin() + static_cast<std::ptrdiff_t>(writer) + 1, starts.begin() + static_cast<std::ptrdiff_t>(index) + 1, false);
                }
                if (isOrderingPoint(instruction, target))
                {
                    writer = count;
                }
                else if (writesFlags(flags))
                {
                    writer = index;
                }
            }
            return starts;
        }
    }

    Dependence dependence(const Block& block, const Host& host)
    {
        const std::size_t count = block.Instructions.size();
        const std::vector<bool> starts = groupStarts(block, host);
        Dependence found;
        found.Offsets.push_back(0);
        Progress progress{ .Registers = std::vector<Use>(block.Registers.size()), .Context = {}, .Homes = std::vector<Use>(host.Homes.size()), .Elsewhere = {}, .Committed = {}, .Everything = {} };
        Group group{ .Number = 0, .Earlier = found.Earlier, .Read = {}, .Written = {} };
        for (std::size_t first = 0; first < count;)
        {
            std::size_t next = first + 1;
            while (next < count && !starts[next])
            {
                next++;
            }
            group.Number = static_cast<std::uint32_t>(found.Starts.size());
            group.Read.clear();
            group.Written.clear();
            found.Starts.push_back(static_cast<std::uint32_t>(first));
            bool ordering = false;
            for (std::size_t index = first; index < next; index++)
            {
                const Instruction& instruction = block.Instructions[index];
                // One that reads flags no instruction since an ordering point wrote is
                // one itself: what it reads is from before.
                const bool reader = instruction.Kind == InstructionKind::Host && readsFlags(host.Instructions[instruction.Code].Flags) && instruction.FlagsRead == NoRegister && index == first;
                if (isOrderingPoint(instruction, host) || reader)
                {
                    ordering = true;
                }
                else
                {
                    touchInstruction(group, progress, instruction, host);
                }
            }
            if (ordering)
            {
                write(group, progress.Everything);
            }
            else
            {
                read(group, progress.Everything);
            }
            // The group's own dependencies, ascending and each once.
            const auto own = found.Earlier.begin() + found.Offsets.back();
            std::sort(own, found.Earlier.end());
            found.Earlier.erase(std::unique(own, found.Earlier.end()), found.Earlier.end());
            found.Offsets.push_back(static_cast<std::uint32_t>(found.Earlier.size()));
            // What it did to the places, for the groups after it.
            for (Use* place : group.Written)
            {
                place->Writer = group.Number;
                place->Readers.clear();
            }
            for (Use* place : group.Read)
            {
                if (place->Writer != group.Number && (place->Readers.empty() || place->Readers.back() != group.Number))
                {
                    place->Readers.push_back(group.Number);
                }
            }
            first = next;
        }
        found.Starts.push_back(static_cast<std::uint32_t>(count));
        return found;
    }

    bool holds(const Dependence& dependence, std::span<const std::uint32_t> order)
    {
        const std::uint32_t count = dependence.groupCount();
        if (order.size() != count)
        {
            return false;
        }
        std::vector<std::uint32_t> placeOf(count, NoGroup);
        for (std::uint32_t place = 0; place < count; place++)
        {
            if (order[place] >= count || placeOf[order[place]] != NoGroup)
            {
                return false;
            }
            placeOf[order[place]] = place;
        }
        for (std::uint32_t group = 0; group < count; group++)
        {
            for (const std::uint32_t earlier : dependence.earlierOf(group))
            {
                if (placeOf[earlier] > placeOf[group])
                {
                    return false;
                }
            }
        }
        return true;
    }
}
