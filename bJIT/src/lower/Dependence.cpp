#include "lower/Dependence.hpp"

#include <algorithm>
#include <cstddef>

namespace bjit::lower
{
    namespace
    {
        constexpr std::uint32_t NoGroup = UINT32_MAX;
        constexpr std::uint32_t NoReader = UINT32_MAX;

        // What has touched a place so far: the group that last wrote it, and the last of
        // those that have read it since, in the readers' arena.
        struct Use
        {
            std::uint32_t Writer = NoGroup;
            std::uint32_t LastReader = NoReader;
        };

        // A group that read a place, and the reader before it of that place.
        struct Reader
        {
            std::uint32_t Group;
            std::uint32_t Before;
        };

        // Bytes of the thread's context that an instruction named, and their place.
        struct ContextSpan
        {
            std::int32_t Offset = 0;
            std::uint8_t Size = 0;
            std::uint32_t Place = 0;
        };

        // The places the groups touch, each a Use in Places: all memory but the
        // context's, the guest's and the host's own; guest state as a fault would leave
        // it, read by what writes memory and written by an access that may fault; what
        // an ordering point writes and every group reads; then the virtual registers by
        // number, the flags registers among them; the homes that are places by number
        // among the host's; and last the context's spans, as they are named.
        constexpr std::uint32_t Elsewhere = 0;
        constexpr std::uint32_t Committed = 1;
        constexpr std::uint32_t Everything = 2;
        constexpr std::uint32_t FirstRegister = 3;

        // A walk's scratch, kept from block to block so that a walk allocates nothing
        // once the thread has walked a block as large.
        struct Progress
        {
            std::vector<Use> Places;
            std::vector<Reader> Readers;
            std::vector<ContextSpan> Context;
            std::uint32_t FirstHome = 0;
            // What the group being walked is to do to the places once all of its
            // instructions have been seen: a group's own instructions do not order one
            // another.
            std::vector<std::uint32_t> Read;
            std::vector<std::uint32_t> Written;
            // Whether each instruction starts a group, and whether it is an ordering point.
            std::vector<bool> Starts;
            std::vector<bool> Ordering;

            void start(std::size_t registers, std::size_t homes)
            {
                FirstHome = FirstRegister + static_cast<std::uint32_t>(registers);
                Places.assign(FirstHome + homes, Use{});
                Readers.clear();
                Context.clear();
            }
        };

        // The dependencies of the group being walked.
        struct Group
        {
            std::uint32_t Number = 0;
            std::vector<std::uint32_t>& Earlier;
            Progress& Walk;
        };

        void dependOn(Group& group, std::uint32_t earlier)
        {
            if (earlier != NoGroup && earlier != group.Number)
            {
                group.Earlier.push_back(earlier);
            }
        }

        // On the writer of a place, and where written, on its readers since.
        void orderAfter(Group& group, std::uint32_t place, bool writes)
        {
            const Use& use = group.Walk.Places[place];
            dependOn(group, use.Writer);
            for (std::uint32_t reader = writes ? use.LastReader : NoReader; reader != NoReader; reader = group.Walk.Readers[reader].Before)
            {
                dependOn(group, group.Walk.Readers[reader].Group);
            }
        }

        void read(Group& group, std::uint32_t place)
        {
            orderAfter(group, place, false);
            group.Walk.Read.push_back(place);
        }

        void write(Group& group, std::uint32_t place)
        {
            orderAfter(group, place, true);
            group.Walk.Written.push_back(place);
        }

        void touch(Group& group, std::uint32_t place, Access access)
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
        void touchContext(Group& group, const Memory& memory, Access access)
        {
            Progress& walk = group.Walk;
            const std::int64_t first = memory.Displacement;
            const std::int64_t last = first + memory.Size;
            std::uint32_t own = NoReader;
            for (const ContextSpan& named : walk.Context)
            {
                if (named.Offset == memory.Displacement && named.Size == memory.Size)
                {
                    own = named.Place;
                }
                else if (named.Offset < last && first < std::int64_t{ named.Offset } + named.Size)
                {
                    // Another span's use orders this one, and stays its own.
                    orderAfter(group, named.Place, writes(access));
                }
            }
            if (own == NoReader)
            {
                own = static_cast<std::uint32_t>(walk.Places.size());
                walk.Places.push_back(Use{});
                walk.Context.push_back({ .Offset = memory.Displacement, .Size = memory.Size, .Place = own });
            }
            touch(group, own, access);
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
            const std::uint8_t index = isStorage(reg.Class) ? homeIndex(host, reg) : NoHomeIndex;
            return index == NoHomeIndex ? host.Homes.size() : index;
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

        void touchInstruction(Group& group, const Instruction& instruction, const Host& host)
        {
            // Guest state is the context's bytes, the guest's memory and what the homes
            // hold: memory that is neither is not told apart from them.
            bool writesMemory = false;
            for (std::uint32_t index = 0; index < instruction.OperandCount; index++)
            {
                const Operand& operand = instruction.Operands[index];
                if (operand.Kind == OperandKind::Virtual)
                {
                    touch(group, FirstRegister + operand.Virtual, operand.Access);
                }
                else if (operand.Kind == OperandKind::Host)
                {
                    touch(group, group.Walk.FirstHome + static_cast<std::uint32_t>(homeOf(host, operand.Host)), operand.Access);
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
                                read(group, FirstRegister + address.Number);
                            }
                        });
                        touch(group, Elsewhere, operand.Access);
                    }
                    else
                    {
                        touchContext(group, memory, operand.Access);
                    }
                    writesMemory = writesMemory || writes(operand.Access);
                }
            }
            if (instruction.FlagsRead != NoRegister)
            {
                read(group, FirstRegister + instruction.FlagsRead);
            }
            if (instruction.FlagsWritten != NoRegister)
            {
                write(group, FirstRegister + instruction.FlagsWritten);
            }
            if (instruction.Landing != NoLabel)
            {
                write(group, Committed);
            }
            else if (writesMemory)
            {
                read(group, Committed);
            }
        }

        // Whether each instruction starts a group: all but those that stay with the
        // instruction before them, for the flags it left. And whether each is an
        // ordering point, for the walk.
        void groupStarts(const Block& block, const Host& target, std::vector<bool>& starts, std::vector<bool>& ordering)
        {
            const std::size_t count = block.Instructions.size();
            starts.assign(count, true);
            ordering.assign(count, false);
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
                ordering[index] = isOrderingPoint(instruction, target);
                if (ordering[index])
                {
                    writer = count;
                }
                else if (writesFlags(flags))
                {
                    writer = index;
                }
            }
        }
    }

    Dependence dependence(const Block& block, const Host& host)
    {
        Dependence found;
        dependence(block, host, found);
        return found;
    }

    void dependence(const Block& block, const Host& host, Dependence& found)
    {
        const std::size_t count = block.Instructions.size();
        thread_local Progress s_Progress;
        Progress& progress = s_Progress;
        progress.start(block.Registers.size(), host.Homes.size());
        groupStarts(block, host, progress.Starts, progress.Ordering);
        const std::vector<bool>& starts = progress.Starts;
        found.Starts.clear();
        found.Offsets.clear();
        found.Earlier.clear();
        found.Offsets.reserve(count + 1);
        found.Starts.reserve(count + 1);
        found.Offsets.push_back(0);
        Group group{ .Number = 0, .Earlier = found.Earlier, .Walk = progress };
        for (std::size_t first = 0; first < count;)
        {
            std::size_t next = first + 1;
            while (next < count && !starts[next])
            {
                next++;
            }
            group.Number = static_cast<std::uint32_t>(found.Starts.size());
            progress.Read.clear();
            progress.Written.clear();
            found.Starts.push_back(static_cast<std::uint32_t>(first));
            bool ordering = false;
            for (std::size_t index = first; index < next; index++)
            {
                const Instruction& instruction = block.Instructions[index];
                // One that reads flags no instruction since an ordering point wrote is
                // one itself: what it reads is from before.
                const bool reader = instruction.Kind == InstructionKind::Host && readsFlags(host.Instructions[instruction.Code].Flags) && instruction.FlagsRead == NoRegister && index == first;
                if (progress.Ordering[index] || reader)
                {
                    ordering = true;
                }
                else
                {
                    touchInstruction(group, instruction, host);
                }
            }
            if (ordering)
            {
                write(group, Everything);
            }
            else
            {
                read(group, Everything);
            }
            // The group's own dependencies, ascending and each once.
            const auto own = found.Earlier.begin() + found.Offsets.back();
            std::sort(own, found.Earlier.end());
            found.Earlier.erase(std::unique(own, found.Earlier.end()), found.Earlier.end());
            found.Offsets.push_back(static_cast<std::uint32_t>(found.Earlier.size()));
            // What it did to the places, for the groups after it.
            for (const std::uint32_t place : progress.Written)
            {
                progress.Places[place] = { .Writer = group.Number, .LastReader = NoReader };
            }
            for (const std::uint32_t place : progress.Read)
            {
                Use& use = progress.Places[place];
                if (use.Writer != group.Number && (use.LastReader == NoReader || progress.Readers[use.LastReader].Group != group.Number))
                {
                    progress.Readers.push_back({ .Group = group.Number, .Before = use.LastReader });
                    use.LastReader = static_cast<std::uint32_t>(progress.Readers.size() - 1);
                }
            }
            first = next;
        }
        found.Starts.push_back(static_cast<std::uint32_t>(count));
    }

    bool holds(const Dependence& dependence, std::span<const std::uint32_t> order)
    {
        const std::uint32_t count = dependence.groupCount();
        if (order.size() != count)
        {
            return false;
        }
        thread_local std::vector<std::uint32_t> s_PlaceOf;
        std::vector<std::uint32_t>& placeOf = s_PlaceOf;
        placeOf.assign(count, NoGroup);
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
