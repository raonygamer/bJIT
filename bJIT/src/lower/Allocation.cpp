#include "lower/Allocation.hpp"

#include "lower/Builder.hpp"
#include "support/Problem.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        constexpr std::string_view Stage = "placement";

        // Of Place::Slot: none yet.
        constexpr std::uint32_t NoSlot = UINT32_MAX;

        // Of Allocation's home numbers: none.
        constexpr std::uint32_t NoHome = UINT32_MAX;

        // Of Allocation's makers: none.
        constexpr std::uint32_t NoMaker = UINT32_MAX;

        // Which register of the host's a virtual register is in, if any.
        enum class Holder : std::uint8_t
        {
            None,
            // A temporary, which holds nothing else.
            Temporary,
            // A home: the virtual register is the part of guest state the home holds, for
            // as long as nothing writes the home.
            Home
        };

        // Where a virtual register is: in Register by its holder, and in its spill slot
        // too where Stored.
        struct Place
        {
            Holder In = Holder::None;
            HostRegister Register;
            bool Stored = false;
            std::uint32_t Slot = NoSlot;
        };

        // What an allocation keeps of a block, kept from block to block, so that one
        // allocates nothing once the thread has placed a block as large; see Allocation's
        // members of the same names.
        struct AllocationScratch
        {
            std::vector<Place> Places;
            std::vector<std::uint32_t> NextCall;
            std::vector<std::uint32_t> EndsIn;
            std::vector<std::uint32_t> MadeBy;
            std::vector<bool> Slotted;
            std::array<std::vector<std::uint32_t>, RegisterClassCount> Occupants;
            std::vector<std::uint32_t> Aliases;
            std::vector<std::uint32_t> Visited;
        };

        // Places one block: each instruction of from, by its kind, into to.
        class Allocation
        {
        public:
            Allocation(const Block& from, const Host& host, const Liveness& liveness, AllocationChoices choices, Block& to, AllocationScratch& scratch) :
                m_From(from),
                m_Host(host),
                m_Liveness(liveness),
                m_Targeted(choices.Targeted),
                m_Kept(choices.Kept),
                m_Borrowed(choices.Borrowed),
                m_Narrowed(choices.Narrowed),
                m_To(to),
                m_Out(to),
                m_Places(scratch.Places),
                m_NextCall(scratch.NextCall),
                m_EndsIn(scratch.EndsIn),
                m_MadeBy(scratch.MadeBy),
                m_Slotted(scratch.Slotted),
                m_Occupants(scratch.Occupants),
                m_Aliases(scratch.Aliases),
                m_Visited(scratch.Visited)
            {
                m_Places.assign(from.Registers.size(), Place{});
                m_NextCall.assign(from.Instructions.size() + 1, UINT32_MAX);
                m_EndsIn.assign(from.Registers.size(), NoHome);
                m_MadeBy.assign(from.Registers.size(), NoMaker);
                m_Slotted.assign(from.Registers.size(), false);
                m_Aliases.clear();
                if (choices.Remade)
                {
                    findMakers();
                }
                for (std::size_t index = from.Instructions.size(); index-- > 0;)
                {
                    m_NextCall[index] = from.Instructions[index].Kind == InstructionKind::Call ? static_cast<std::uint32_t>(index) : m_NextCall[index + 1];
                }
                for (std::size_t held = 0; held < RegisterClassCount; held++)
                {
                    m_Occupants[held].assign(host.Temporaries[held].size(), NoRegister);
                }
                for (const Instruction& instruction : from.Instructions)
                {
                    const Operand& to = instruction.Operands[0];
                    const Operand& copied = instruction.Operands[1];
                    if (instruction.Kind != InstructionKind::Copy || to.Kind != OperandKind::Host || copied.Kind != OperandKind::Virtual || m_EndsIn[copied.Virtual] != NoHome)
                    {
                        continue;
                    }
                    const auto home = std::ranges::find(host.Homes, to.Host, &Home::Register);
                    if (home != host.Homes.end())
                    {
                        m_EndsIn[copied.Virtual] = static_cast<std::uint32_t>(home - host.Homes.begin());
                    }
                }
            }

            std::optional<Failure> run()
            {
                for (m_Index = 0; m_Index < m_From.Instructions.size(); m_Index++)
                {
                    const Instruction& instruction = m_From.Instructions[m_Index];
                    name(instruction);
                    if (Problem problem = (this->*KindTable[static_cast<std::size_t>(instruction.Kind)])(instruction))
                    {
                        return Failure{ .Stage = Stage, .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: {}", m_Index, *problem) };
                    }
                }
                return std::nullopt;
            }

            std::uint32_t slotCount() const noexcept
            {
                return m_SlotCount;
            }

        private:
            // The virtual registers the instruction names, each once, and whether it
            // reads and writes each: one that addresses memory is read.
            void name(const Instruction& instruction)
            {
                m_NamedCount = 0;
                m_Operation = instruction.Operation;
                const auto named = [&](std::uint32_t reg, bool read, bool written)
                {
                    std::uint32_t at = 0;
                    while (at < m_NamedCount && m_Named[at] != reg)
                    {
                        at++;
                    }
                    if (at == m_NamedCount)
                    {
                        m_Named[m_NamedCount] = reg;
                        m_Read[m_NamedCount] = false;
                        m_Written[m_NamedCount] = false;
                        m_NamedCount++;
                    }
                    m_Read[at] = m_Read[at] || read;
                    m_Written[at] = m_Written[at] || written;
                };
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Virtual)
                    {
                        named(operand.Virtual, reads(operand.Access), writes(operand.Access));
                    }
                    else if (operand.Kind == OperandKind::Memory)
                    {
                        forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                        {
                            if (address.Virtual)
                            {
                                named(address.Number, true, false);
                            }
                        });
                    }
                }
            }

            bool isNamed(std::uint32_t reg) const noexcept
            {
                return std::find(m_Named.begin(), m_Named.begin() + m_NamedCount, reg) != m_Named.begin() + m_NamedCount;
            }

            // Whether the instruction or one after it reads the register, and whether one
            // after it does.
            bool needed(std::uint32_t reg) const noexcept
            {
                return m_Liveness.LastRead[reg] != NeverRead && m_Liveness.LastRead[reg] >= m_Index;
            }

            bool readAfter(std::uint32_t reg) const noexcept
            {
                return m_Liveness.readAfter(reg, m_Index);
            }

            RegisterClass classOf(std::uint32_t reg) const noexcept
            {
                return m_From.Registers[reg].Class;
            }

            // Whether the register is in its slot and nowhere else, an instruction's operand
            // there: the host has no temporary of its class, as of an x87 value's.
            bool isSlotBound(std::uint32_t reg) const
            {
                return m_Host.Temporaries[static_cast<std::size_t>(classOf(reg))].empty();
            }

            // The register's spill slot, its own from the first time it is asked for.
            Operand slot(std::uint32_t reg, Access access)
            {
                Place& place = m_Places[reg];
                if (place.Slot == NoSlot)
                {
                    place.Slot = m_SlotCount++;
                }
                return slotOperand(place.Slot, access);
            }

            // Which of its class's temporaries the register of the host's is.
            std::uint32_t& occupant(HostRegister temporary)
            {
                const auto held = static_cast<std::size_t>(temporary.Class);
                const std::span<const HostRegister> temporaries = m_Host.Temporaries[held];
                const auto at = static_cast<std::size_t>(std::ranges::find(temporaries, temporary) - temporaries.begin());
                return m_Occupants[held][at];
            }

            // Each virtual register written once, by a host instruction that makes it of an
            // immediate alone and leaves the flags: that instruction's number.
            void findMakers()
            {
                std::vector<std::uint8_t> written(m_From.Registers.size(), 0);
                for (std::uint32_t index = 0; index < m_From.Instructions.size(); index++)
                {
                    const Instruction& instruction = m_From.Instructions[index];
                    for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                    {
                        const Operand& operand = instruction.Operands[i];
                        if (operand.Kind == OperandKind::Virtual && writes(operand.Access))
                        {
                            written[operand.Virtual] = static_cast<std::uint8_t>(std::min(written[operand.Virtual] + 1, 2));
                            m_MadeBy[operand.Virtual] = makes(instruction) ? index : NoMaker;
                        }
                    }
                }
                for (std::uint32_t reg = 0; reg < written.size(); reg++)
                {
                    if (written[reg] != 1)
                    {
                        m_MadeBy[reg] = NoMaker;
                    }
                }
            }

            bool makes(const Instruction& instruction) const
            {
                if (instruction.Kind != InstructionKind::Host || instruction.Code >= m_Host.Instructions.size() || instruction.OperandCount != 2 || instruction.Landing != NoLabel)
                {
                    return false;
                }
                const HostInstruction& known = m_Host.Instructions[instruction.Code];
                const Operand& to = instruction.Operands[0];
                return known.Flags == FlagEffect::Leaves && !known.Conditional && to.Kind == OperandKind::Virtual && !reads(to.Access) && instruction.Operands[1].Kind == OperandKind::Immediate;
            }

            bool isMade(std::uint32_t reg) const noexcept
            {
                return m_MadeBy[reg] != NoMaker;
            }

            // A copy of the register's value: of its bits alone where narrowed, and it is a
            // general register's of no more than those of a register's narrowest write.
            void copyValue(const Operand& to, const Operand& from, std::uint32_t reg)
            {
                m_Out.copy(to, from, m_Operation);
                if (m_Narrowed && classOf(reg) == RegisterClass::General && bil::bitWidth(m_From.Registers[reg].Type) <= NarrowestRegisterWrite)
                {
                    m_To.Instructions.back().Width = NarrowestRegisterWrite;
                }
            }

            // The register's value into to, a register of the host's: from its slot, or made
            // again where it is made so and its slot does not hold it.
            void reload(const Operand& to, std::uint32_t reg)
            {
                if (!isMade(reg) || m_Slotted[reg])
                {
                    copyValue(to, slot(reg, Access::Read), reg);
                    return;
                }
                Instruction made = m_From.Instructions[m_MadeBy[reg]];
                made.Operands[0] = to;
                made.Operation = m_Operation;
                m_To.Instructions.push_back(made);
            }

            // The slot holds the register's value from here, where a register of the
            // host's does; or one made again need not, but for a call, slotted.
            void store(std::uint32_t reg, bool slotted = false)
            {
                Place& place = m_Places[reg];
                const bool held = place.Stored && (!slotted || !isMade(reg) || m_Slotted[reg]);
                if (held || place.In == Holder::None)
                {
                    return;
                }
                if (isMade(reg) && !slotted)
                {
                    place.Stored = true;
                    return;
                }
                m_Out.copy(slot(reg, Access::Write), hostOperand(place.Register, Access::Read), m_Operation);
                place.Stored = true;
                m_Slotted[reg] = true;
            }

            // The register is in no register of the host's from here.
            void release(std::uint32_t reg)
            {
                Place& place = m_Places[reg];
                if (place.In == Holder::Temporary)
                {
                    occupant(place.Register) = NoRegister;
                }
                else if (place.In == Holder::Home)
                {
                    std::erase(m_Aliases, reg);
                }
                place.In = Holder::None;
            }

            // Out of its register of the host's, and in its slot where it is still read.
            void spill(std::uint32_t reg)
            {
                if (needed(reg))
                {
                    store(reg);
                }
                release(reg);
            }

            // Whether a call is between the instruction and the last to read the register,
            // where a register may be kept across one.
            bool crosses(std::uint32_t reg) const noexcept
            {
                const std::uint32_t last = m_Liveness.LastRead[reg];
                return m_Kept && last != NeverRead && m_NextCall[m_Index] < last;
            }

            // A temporary of the class that holds nothing. Where a register may be kept
            // across a call: by choice one a call keeps for a value that is across one,
            // and one a call changes for any other, which leaves the first for those; or
            // only one a call keeps.
            std::optional<HostRegister> freeTemporary(RegisterClass held, bool across = false, bool only = false) const
            {
                const auto index = static_cast<std::size_t>(held);
                std::optional<HostRegister> other;
                for (std::size_t at = 0; at < m_Occupants[index].size(); at++)
                {
                    if (m_Occupants[index][at] != NoRegister)
                    {
                        continue;
                    }
                    const HostRegister temporary = m_Host.Temporaries[index][at];
                    if (!m_Kept || m_Host.Clobbered(temporary) != across)
                    {
                        return temporary;
                    }
                    if (!other)
                    {
                        other = temporary;
                    }
                }
                return only ? std::nullopt : other;
            }

            void occupy(std::uint32_t reg, HostRegister temporary)
            {
                occupant(temporary) = reg;
                m_Places[reg].In = Holder::Temporary;
                m_Places[reg].Register = temporary;
            }

            // A temporary for the register, which is in none: a free one, or that of a
            // register the instruction does not name, by choice one that costs no store, as
            // one made again does not,
            // and of those that do, the one read again last.
            bool take(std::uint32_t reg)
            {
                const RegisterClass held = classOf(reg);
                if (const std::optional<HostRegister> free = freeTemporary(held, crosses(reg)))
                {
                    occupy(reg, *free);
                    return true;
                }
                const std::vector<std::uint32_t>& occupants = m_Occupants[static_cast<std::size_t>(held)];
                // The cost of giving each up: none, or the instruction it is read at last.
                std::uint32_t victim = NoRegister;
                std::uint64_t least = UINT64_MAX;
                for (const std::uint32_t other : occupants)
                {
                    if (isNamed(other))
                    {
                        continue;
                    }
                    const bool costless = !needed(other) || m_Places[other].Stored || isMade(other);
                    const std::uint64_t cost = costless ? 0 : std::uint64_t{ UINT32_MAX } - m_Liveness.LastRead[other] + 1;
                    if (cost < least)
                    {
                        least = cost;
                        victim = other;
                    }
                }
                if (victim == NoRegister)
                {
                    return false;
                }
                const HostRegister temporary = m_Places[victim].Register;
                spill(victim);
                occupy(reg, temporary);
                return true;
            }

            // The home that the register of the host's is, where a virtual register may
            // be it: one that holds its part whole, of a class that has temporaries.
            bool isAlias(HostRegister reg, RegisterClass held) const
            {
                if (reg.Class != held || m_Host.Temporaries[static_cast<std::size_t>(held)].empty())
                {
                    return false;
                }
                const std::uint8_t home = homeIndex(m_Host, reg);
                return home != NoHomeIndex && m_Host.Homes[home].Whole;
            }

            void alias(std::uint32_t reg, HostRegister home)
            {
                m_Places[reg] = { .In = Holder::Home, .Register = home, .Stored = false, .Slot = m_Places[reg].Slot };
                m_Aliases.push_back(reg);
            }

            // Another home that holds what the home does: the last copy placed into it is
            // from the home, nothing placed since writes either, and nothing between may
            // change a register behind the block's back, as a call, a hooked or watched
            // instruction, a label or an exit may. None is another virtual register.
            std::optional<HostRegister> copiedHome(HostRegister home) const
            {
                std::array<HostRegister, 8> written{};
                std::size_t writtenCount = 0;
                const auto wrote = [&](HostRegister reg)
                {
                    return std::ranges::find(written.begin(), written.begin() + static_cast<std::ptrdiff_t>(writtenCount), reg) != written.begin() + static_cast<std::ptrdiff_t>(writtenCount);
                };
                for (std::size_t at = m_To.Instructions.size(); at-- > 0;)
                {
                    const Instruction& instruction = m_To.Instructions[at];
                    if (instruction.Kind == InstructionKind::Marker)
                    {
                        const Marker& marker = m_From.Markers[instruction.Detail];
                        if (marker.Hooked || marker.Watched)
                        {
                            return std::nullopt;
                        }
                        continue;
                    }
                    if (instruction.Kind != InstructionKind::Copy && instruction.Kind != InstructionKind::Host)
                    {
                        return std::nullopt;
                    }
                    const Operand& to = instruction.Operands[0];
                    const Operand& from = instruction.Operands[1];
                    const bool copied = instruction.Kind == InstructionKind::Copy && to.Kind == OperandKind::Host && from.Kind == OperandKind::Host && from.Host == home && to.Host != home;
                    if (copied && !wrote(to.Host) && isAlias(to.Host, home.Class) && std::ranges::none_of(m_Aliases, [&](std::uint32_t other)
                    {
                        return m_Places[other].Register == to.Host;
                    }))
                    {
                        return to.Host;
                    }
                    for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                    {
                        const Operand& operand = instruction.Operands[i];
                        if (operand.Kind != OperandKind::Host || !writes(operand.Access))
                        {
                            continue;
                        }
                        if (operand.Host == home || writtenCount == written.size())
                        {
                            return std::nullopt;
                        }
                        written[writtenCount++] = operand.Host;
                    }
                }
                return std::nullopt;
            }

            // The home is written next: the virtual registers that are it and are still
            // read go to another home that holds the same, to a free temporary, where one
            // may hold them from here, or to their slots.
            void vacate(HostRegister home, bool temporaries, bool kept = false)
            {
                for (std::size_t at = 0; at < m_Aliases.size();)
                {
                    const std::uint32_t reg = m_Aliases[at];
                    Place& place = m_Places[reg];
                    if (place.Register != home)
                    {
                        at++;
                        continue;
                    }
                    if (const std::optional<HostRegister> same = temporaries && !kept && m_Borrowed && needed(reg) ? copiedHome(home) : std::nullopt)
                    {
                        place.Register = *same;
                        at++;
                        continue;
                    }
                    // Before a call, only a temporary the call keeps, and only for what
                    // is read after it.
                    const std::optional<HostRegister> free = kept ? (readAfter(reg) ? freeTemporary(classOf(reg), true, true) : std::nullopt) : temporaries && needed(reg) ? freeTemporary(classOf(reg), crosses(reg))
                                                                                                                                                                           : std::nullopt;
                    if (free)
                    {
                        copyValue(hostOperand(*free, Access::Write), hostOperand(home, Access::Read), reg);
                        m_Aliases.erase(m_Aliases.begin() + static_cast<std::ptrdiff_t>(at));
                        occupy(reg, *free);
                        continue;
                    }
                    // Erases it from the homes' registers.
                    spill(reg);
                }
            }

            // What an operand of the host's writes, where it is a home.
            void vacateWritten(const Instruction& instruction)
            {
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Host && writes(operand.Access))
                    {
                        vacate(operand.Host, true);
                    }
                }
            }

            // Every virtual register in a register of the host's, to visit.
            template <typename Visitor>
            void each(Visitor&& visit)
            {
                for (const std::vector<std::uint32_t>& occupants : m_Occupants)
                {
                    // By number: visit may give a temporary up.
                    for (std::size_t at = 0; at < occupants.size(); at++)
                    {
                        if (occupants[at] != NoRegister)
                        {
                            visit(occupants[at]);
                        }
                    }
                }
                m_Visited.assign(m_Aliases.begin(), m_Aliases.end());
                for (const std::uint32_t reg : m_Visited)
                {
                    visit(reg);
                }
            }

            // The block may go on at the label from here: what is live there is in its
            // slot.
            void settle(std::uint32_t label)
            {
                each([&](std::uint32_t reg)
                {
                    if (m_Liveness.liveAt(label, reg))
                    {
                        store(reg);
                    }
                });
            }

            // Every virtual register out of the host's registers, stored where still read.
            void spillAll()
            {
                each([&](std::uint32_t reg)
                {
                    spill(reg);
                });
            }

            // The home the register's value goes to, where the instruction may write the
            // register there: the first copy of it after the instruction is to a home
            // that may be a virtual register, or to a register that it is read last by,
            // whose first copy is so in turn, Liveness has the home free from the
            // instruction to that copy, and the instruction does not need the home after
            // it writes it: it does not name the home, and no other virtual register still
            // read is the home; or it only writes the register, and only reads the home
            // and what is in it here and nowhere after, but for one other read after,
            // which goes to a free temporary first. An instruction of the host's with
            // more than one operand is one of the host's, which reads before it writes.
            // Read after the copy, it is read from the home, or where vacate moves it
            // before the home is written.
            std::optional<HostRegister> target(std::uint32_t reg, bool read) const
            {
                const std::uint32_t last = m_Liveness.LastRead[reg];
                if (!m_Targeted || last == NeverRead || last <= m_Index)
                {
                    return std::nullopt;
                }
                // The first copy of it, or of what it is copied to last, and so on.
                std::uint32_t copied = m_Index;
                std::uint32_t copiedReg = reg;
                for (;;)
                {
                    const std::uint32_t copiedLast = m_Liveness.LastRead[copiedReg];
                    if (copiedLast == NeverRead || copiedLast <= copied)
                    {
                        return std::nullopt;
                    }
                    std::uint32_t at = copied + 1;
                    for (; at <= copiedLast; at++)
                    {
                        const Instruction& read = m_From.Instructions[at];
                        if (read.Kind == InstructionKind::Copy && read.Operands[1].Kind == OperandKind::Virtual && read.Operands[1].Virtual == copiedReg)
                        {
                            break;
                        }
                    }
                    if (at > copiedLast)
                    {
                        return std::nullopt;
                    }
                    copied = at;
                    const Operand& to = m_From.Instructions[copied].Operands[0];
                    if (to.Kind == OperandKind::Host)
                    {
                        break;
                    }
                    if (to.Kind != OperandKind::Virtual || copiedLast != copied || classOf(to.Virtual) != classOf(reg))
                    {
                        return std::nullopt;
                    }
                    copiedReg = to.Virtual;
                }
                const Instruction& end = m_From.Instructions[copied];
                const HostRegister home = end.Operands[0].Host;
                if (home == m_Host.ExitTarget)
                {
                    return copiedReg == reg && exitTarget(reg, copied) ? std::optional(home) : std::nullopt;
                }
                if (!isAlias(home, classOf(reg)))
                {
                    return std::nullopt;
                }
                const std::size_t index = homeIndex(m_Host, home);
                if (!m_Liveness.homeFree(index, m_Index, copied - 1))
                {
                    return std::nullopt;
                }
                const Instruction& instruction = m_From.Instructions[m_Index];
                const bool readFirst = !read && instruction.Kind == InstructionKind::Host;
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    bool addressed = false;
                    if (operand.Kind == OperandKind::Memory)
                    {
                        forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                        {
                            addressed = addressed || (!address.Virtual && address.Host == home);
                        });
                    }
                    const bool named = operand.Kind == OperandKind::Host && operand.Host == home;
                    if ((addressed || named) && (!readFirst || (named && writes(operand.Access))))
                    {
                        return std::nullopt;
                    }
                }
                // Another still read after it goes to a temporary first, where one is free:
                // one at most.
                bool moved = false;
                for (const std::uint32_t other : m_Aliases)
                {
                    if (other == reg || m_Places[other].Register != home || !needed(other))
                    {
                        continue;
                    }
                    const bool movable = readFirst && !moved && freeTemporary(classOf(other), crosses(other)).has_value();
                    if (!readFirst || (readAfter(other) && !movable))
                    {
                        return std::nullopt;
                    }
                    moved = moved || readAfter(other);
                }
                return home;
            }

            // Whether the register may be written in the exit's target where the
            // instruction writes it, the copy at copied being what leaves it there and the
            // last to read it: the instruction is one of the host's, and between them only
            // the host's instructions and copies, none of which names the target, as the
            // encoder's own code, a call's, a marker's, an exit's, may use it.
            bool exitTarget(std::uint32_t reg, std::uint32_t copied) const
            {
                const Instruction& instruction = m_From.Instructions[m_Index];
                if (classOf(reg) != m_Host.ExitTarget.Class || instruction.Kind != InstructionKind::Host || m_Liveness.LastRead[reg] != copied)
                {
                    return false;
                }
                const auto names = [&](const Instruction& other)
                {
                    for (std::uint32_t i = 0; i < other.OperandCount; i++)
                    {
                        const Operand& operand = other.Operands[i];
                        bool addressed = false;
                        if (operand.Kind == OperandKind::Memory)
                        {
                            forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                            {
                                addressed = addressed || (!address.Virtual && address.Host == m_Host.ExitTarget);
                            });
                        }
                        if (addressed || (operand.Kind == OperandKind::Host && operand.Host == m_Host.ExitTarget))
                        {
                            return true;
                        }
                    }
                    return false;
                };
                if (names(instruction))
                {
                    return false;
                }
                for (std::uint32_t at = m_Index + 1; at < copied; at++)
                {
                    const Instruction& between = m_From.Instructions[at];
                    if ((between.Kind != InstructionKind::Host && between.Kind != InstructionKind::Copy) || names(between))
                    {
                        return false;
                    }
                }
                return true;
            }

            // The named register in the home its value ends in, with its value where the
            // instruction reads it.
            Problem settleIn(std::uint32_t reg, HostRegister home, bool read)
            {
                const Place before = m_Places[reg];
                release(reg);
                // The others that are the home are read no more, but where the instruction
                // reads them before it writes the home; or they go to a free temporary.
                for (std::size_t at = 0; at < m_Aliases.size();)
                {
                    const std::uint32_t other = m_Aliases[at];
                    if (m_Places[other].Register != home || (needed(other) && !readAfter(other)))
                    {
                        at++;
                        continue;
                    }
                    if (const std::optional<HostRegister> same = m_Borrowed && readAfter(other) ? copiedHome(home) : std::nullopt)
                    {
                        m_Places[other].Register = *same;
                        at++;
                        continue;
                    }
                    const std::optional<HostRegister> free = readAfter(other) ? freeTemporary(classOf(other), crosses(other)) : std::nullopt;
                    if (free)
                    {
                        copyValue(hostOperand(*free, Access::Write), hostOperand(home, Access::Read), other);
                        m_Aliases.erase(m_Aliases.begin() + static_cast<std::ptrdiff_t>(at));
                        occupy(other, *free);
                        continue;
                    }
                    spill(other);
                }
                alias(reg, home);
                if (!read || (before.In == Holder::Home && before.Register == home))
                {
                    return std::nullopt;
                }
                if (before.In == Holder::Home)
                {
                    copyValue(hostOperand(home, Access::Write), hostOperand(before.Register, Access::Read), reg);
                    return std::nullopt;
                }
                if (!before.Stored)
                {
                    return std::format("v{} is read, and is nowhere", reg);
                }
                reload(hostOperand(home, Access::Write), reg);
                return std::nullopt;
            }

            // A home the register may be in from here to where it is last read, though its
            // value does not end there: nothing needs the home's guest value meanwhile, no
            // other virtual register is it, no call is between, and no instruction names it
            // up to that read, nor writes before it a virtual register whose first copy to
            // a home is to it. One nothing reads after it is written, for its flags alone,
            // is in the home for the instruction that writes it.
            std::optional<HostRegister> borrowable(std::uint32_t reg) const
            {
                if (!m_Borrowed)
                {
                    return std::nullopt;
                }
                std::uint32_t last = m_Liveness.LastRead[reg];
                if (last == NeverRead || last <= m_Index)
                {
                    last = m_Index + 1;
                }
                // Its last read a copy to a virtual register, copyBetween hands that one
                // the home: the span runs on to where the last of such a chain is read.
                // One that ends in a home holds it from its copy on: for that home the span
                // stops there.
                constexpr std::size_t MaxChain = 4;
                std::array<std::uint32_t, MaxChain> chain{ reg };
                std::array<std::uint32_t, MaxChain> lasts{ last };
                std::size_t chained = 1;
                while (chained < chain.size() && last < m_From.Instructions.size())
                {
                    const Instruction& read = m_From.Instructions[last];
                    if (read.Kind != InstructionKind::Copy || read.Operands[0].Kind != OperandKind::Virtual || read.Operands[1].Kind != OperandKind::Virtual || read.Operands[1].Virtual != chain[chained - 1])
                    {
                        break;
                    }
                    const std::uint32_t to = read.Operands[0].Virtual;
                    const std::uint32_t toLast = m_Liveness.LastRead[to];
                    if (classOf(to) != classOf(reg) || toLast == NeverRead || toLast <= last)
                    {
                        break;
                    }
                    chain[chained] = to;
                    lasts[chained++] = toLast;
                    last = toLast;
                }
                // What the span up to each read of the chain does to the homes, a bit each,
                // in one walk: those live after an instruction before the read, those an
                // instruction up to it names, and those that a virtual register not of the
                // chain ends in, which an instruction before it writes. A register of the
                // chain beyond a home's own part of it is written no sooner than that part
                // is read last, so all of the chain are left out.
                const auto homeBit = [&](HostRegister reg) -> std::uint64_t
                {
                    const std::uint8_t home = homeIndex(m_Host, reg);
                    return home == NoHomeIndex || home >= Liveness::MaskBits ? 0 : std::uint64_t{ 1 } << home;
                };
                const auto endsBit = [&](std::uint32_t virtualRegister) -> std::uint64_t
                {
                    const std::uint32_t home = m_EndsIn[virtualRegister];
                    return home == NoHome || home >= Liveness::MaskBits ? 0 : std::uint64_t{ 1 } << home;
                };
                const auto ofChain = [&](std::uint32_t other)
                {
                    return std::ranges::find(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(chained), other) != chain.begin() + static_cast<std::ptrdiff_t>(chained);
                };
                std::array<std::uint64_t, MaxChain> busyBy{};
                std::array<std::uint64_t, MaxChain> namedBy{};
                std::array<std::uint64_t, MaxChain> endingBy{};
                std::uint64_t busy = 0;
                std::uint64_t named = 0;
                std::uint64_t ending = 0;
                const std::uint32_t size = static_cast<std::uint32_t>(m_From.Instructions.size());
                for (std::uint32_t at = m_Index, link = 0; link < chained; at++)
                {
                    const std::uint64_t live = at < m_Liveness.HomesAfter.size() ? m_Liveness.HomesAfter[at] : 0;
                    std::uint64_t names = 0;
                    std::uint64_t ends = 0;
                    if (at < size)
                    {
                        const Instruction& instruction = m_From.Instructions[at];
                        for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                        {
                            const Operand& operand = instruction.Operands[i];
                            if (operand.Kind == OperandKind::Host)
                            {
                                names |= homeBit(operand.Host);
                            }
                            else if (operand.Kind == OperandKind::Memory)
                            {
                                forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                                {
                                    names |= address.Virtual ? 0 : homeBit(address.Host);
                                });
                            }
                            else if (operand.Kind == OperandKind::Virtual && writes(operand.Access) && !ofChain(operand.Virtual))
                            {
                                ends |= endsBit(operand.Virtual);
                            }
                        }
                    }
                    // A link read here: its span is what is before, and what this names.
                    while (link < chained && lasts[link] == at)
                    {
                        busyBy[link] = busy;
                        namedBy[link] = named | names;
                        endingBy[link] = ending;
                        link++;
                    }
                    busy |= live;
                    named |= names;
                    ending |= ends;
                }
                // The homes the chain's registers are, where they are among the homes'.
                std::array<std::uint32_t, MaxChain> placedIn{};
                placedIn.fill(NoHome);
                for (const std::uint32_t other : m_Aliases)
                {
                    for (std::size_t link = 0; link < chained; link++)
                    {
                        if (chain[link] == other)
                        {
                            const std::uint8_t home = homeIndex(m_Host, m_Places[other].Register);
                            placedIn[link] = home == NoHomeIndex ? NoHome : home;
                        }
                    }
                }
                // The homes another virtual register not of the chain is.
                std::uint64_t taken = 0;
                for (const std::uint32_t other : m_Aliases)
                {
                    if (!ofChain(other))
                    {
                        taken |= homeBit(m_Places[other].Register);
                    }
                }
                for (std::size_t index = 0; index < m_Host.Homes.size() && index < Liveness::MaskBits; index++)
                {
                    std::size_t held = 1;
                    while (held < chained && m_EndsIn[chain[held]] != index)
                    {
                        held++;
                    }
                    const std::uint32_t reach = lasts[held - 1];
                    const std::uint64_t bit = std::uint64_t{ 1 } << index;
                    const HostRegister home = m_Host.Homes[index].Register;
                    // A register of the chain past the home's own part of it may be the home.
                    bool beyond = false;
                    for (std::size_t link = held; link < chained; link++)
                    {
                        beyond = beyond || placedIn[link] == index;
                    }
                    if (m_NextCall[m_Index] <= reach || !isAlias(home, classOf(reg)) || (busyBy[held - 1] & bit) != 0 || (taken & bit) != 0 || beyond)
                    {
                        continue;
                    }
                    if (((namedBy[held - 1] | endingBy[held - 1]) & bit) == 0)
                    {
                        return home;
                    }
                }
                return std::nullopt;
            }

            // The named register in a register of its own with its value, to read and to
            // write; or without it, to write only. The register is a temporary, the home
            // the value ends in, or one borrowable.
            Problem own(std::uint32_t reg, bool read)
            {
                Place& place = m_Places[reg];
                if (place.In == Holder::Temporary)
                {
                    return std::nullopt;
                }
                if (const std::optional<HostRegister> home = target(reg, read))
                {
                    return settleIn(reg, *home, read);
                }
                const Place before = place;
                release(reg);
                if (const std::optional<HostRegister> home = borrowable(reg))
                {
                    alias(reg, *home);
                    m_Places[reg].Stored = before.Stored;
                }
                else if (!take(reg))
                {
                    return "the host has too few temporaries of the register's class";
                }
                if (!read)
                {
                    return std::nullopt;
                }
                if (before.In == Holder::Home)
                {
                    if (before.Register != place.Register)
                    {
                        copyValue(hostOperand(place.Register, Access::Write), hostOperand(before.Register, Access::Read), reg);
                    }
                    return std::nullopt;
                }
                if (!before.Stored)
                {
                    return std::format("v{} is read, and is nowhere", reg);
                }
                reload(hostOperand(place.Register, Access::Write), reg);
                return std::nullopt;
            }

            // The named register in a register of the host's to read: where it is, or
            // loaded from its slot.
            Problem load(std::uint32_t reg)
            {
                return m_Places[reg].In == Holder::None ? own(reg, true) : std::nullopt;
            }

            // The instruction is done: what it wrote is not in its slot, and what nothing
            // reads again is in no register.
            void finish()
            {
                for (std::uint32_t at = 0; at < m_NamedCount; at++)
                {
                    const std::uint32_t reg = m_Named[at];
                    // But what is in its slot alone, which the instruction wrote there.
                    if (m_Written[at])
                    {
                        m_Places[reg].Stored = isSlotBound(reg);
                    }
                    if (!readAfter(reg))
                    {
                        release(reg);
                    }
                }
            }

            Problem unchanged(const Instruction& instruction)
            {
                m_To.Instructions.push_back(instruction);
                return std::nullopt;
            }

            // A hooked or watched instruction's code is the stubs', which any register may
            // come back changed from, the homes with what the guest's state then is.
            Problem marker(const Instruction& instruction)
            {
                const Marker& marker = m_From.Markers[instruction.Detail];
                if (marker.Hooked || marker.Watched)
                {
                    spillAll();
                }
                return unchanged(instruction);
            }

            Problem label(const Instruction& instruction)
            {
                const std::uint32_t label = instruction.Detail;
                const bool fallen = m_Index == 0 || m_From.Instructions[m_Index - 1].Kind != InstructionKind::Exit || m_From.Instructions[m_Index - 1].Condition != ExitCondition::Always;
                if (fallen)
                {
                    settle(label);
                }
                each([&](std::uint32_t reg)
                {
                    release(reg);
                });
                // Whichever way the label was reached, what is live at it was stored; one made
                // again maybe not in its slot by every way.
                for (std::uint32_t reg = 0; reg < m_Places.size(); reg++)
                {
                    m_Places[reg].Stored = m_Liveness.liveAt(label, reg);
                    m_Slotted[reg] = false;
                }
                return unchanged(instruction);
            }

            // Virtual to virtual: the one read gives its temporary where nothing reads it
            // again, and a home is both; else the copy, to a temporary.
            Problem copyBetween(std::uint32_t to, std::uint32_t from)
            {
                if (to == from)
                {
                    return std::nullopt;
                }
                const Place source = m_Places[from];
                if (source.In == Holder::None && !source.Stored)
                {
                    return std::format("v{} is read, and is nowhere", from);
                }
                if (source.In == Holder::Temporary && !readAfter(from))
                {
                    release(to);
                    release(from);
                    occupy(to, source.Register);
                    return std::nullopt;
                }
                if (source.In == Holder::Home)
                {
                    release(to);
                    alias(to, source.Register);
                    return std::nullopt;
                }
                if (Problem problem = own(to, false))
                {
                    return problem;
                }
                if (source.In == Holder::None)
                {
                    reload(hostOperand(m_Places[to].Register, Access::Write), from);
                    return std::nullopt;
                }
                copyValue(hostOperand(m_Places[to].Register, Access::Write), hostOperand(source.Register, Access::Read), from);
                return std::nullopt;
            }

            // To a virtual register, from a register of the host's or memory.
            Problem copyTo(std::uint32_t to, const Operand& from)
            {
                if (from.Kind == OperandKind::Host && isAlias(from.Host, classOf(to)))
                {
                    release(to);
                    alias(to, from.Host);
                    return std::nullopt;
                }
                if (Problem problem = own(to, false))
                {
                    return problem;
                }
                copyValue(hostOperand(m_Places[to].Register, Access::Write), from, to);
                return std::nullopt;
            }

            // From a virtual register, to a register of the host's or memory.
            Problem copyFrom(const Operand& to, std::uint32_t from)
            {
                const bool toHost = to.Kind == OperandKind::Host;
                // To the home it is: nothing changes.
                if (toHost && m_Places[from].In == Holder::Home && m_Places[from].Register == to.Host)
                {
                    return std::nullopt;
                }
                if (toHost)
                {
                    vacate(to.Host, true);
                }
                const Place& place = m_Places[from];
                // A register of the host's takes it from the slot as well.
                if (toHost && place.In == Holder::None)
                {
                    if (!place.Stored)
                    {
                        return std::format("v{} is read, and is nowhere", from);
                    }
                    reload(to, from);
                    return std::nullopt;
                }
                if (Problem problem = load(from))
                {
                    return problem;
                }
                copyValue(to, hostOperand(place.Register, Access::Read), from);
                return std::nullopt;
            }

            Problem copy(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                const bool toVirtual = to.Kind == OperandKind::Virtual;
                const bool fromVirtual = from.Kind == OperandKind::Virtual;
                if (!toVirtual && !fromVirtual)
                {
                    vacateWritten(instruction);
                    return unchanged(instruction);
                }
                Problem problem = toVirtual && fromVirtual ? copyBetween(to.Virtual, from.Virtual) : toVirtual ? copyTo(to.Virtual, from)
                                                                                                               : copyFrom(to, from.Virtual);
                if (!problem)
                {
                    finish();
                }
                return problem;
            }

            // The handler takes its operands from their slots and leaves its result in
            // one; the call changes the registers the host's convention does not keep.
            Problem call(const Instruction& instruction)
            {
                Instruction placed = instruction;
                const std::vector<std::uint32_t> aliases = m_Aliases;
                for (const std::uint32_t reg : aliases)
                {
                    if (m_Places[reg].In == Holder::Home && m_Host.Clobbered(m_Places[reg].Register))
                    {
                        vacate(m_Places[reg].Register, false, m_Kept);
                    }
                }
                for (std::uint32_t at = 0; at < m_NamedCount; at++)
                {
                    const std::uint32_t reg = m_Named[at];
                    if (!m_Read[at])
                    {
                        // The result's old value is nothing's.
                        release(reg);
                        continue;
                    }
                    if (m_Places[reg].In == Holder::None && !m_Places[reg].Stored)
                    {
                        return std::format("v{} is read, and is nowhere", reg);
                    }
                    // The call takes it from its slot: one made again is made there first,
                    // in a register it leaves again before the call, which may change it:
                    // the homes the call changes were vacated before this.
                    if (isMade(reg) && !m_Slotted[reg] && m_Places[reg].In == Holder::None)
                    {
                        if (Problem problem = own(reg, true))
                        {
                            return problem;
                        }
                        store(reg, true);
                        release(reg);
                        continue;
                    }
                    store(reg, true);
                }
                each([&](std::uint32_t reg)
                {
                    if (m_Places[reg].In == Holder::Temporary && (!m_Kept || m_Host.Clobbered(m_Places[reg].Register)))
                    {
                        spill(reg);
                    }
                });
                for (std::uint32_t i = 0; i < placed.OperandCount; i++)
                {
                    Operand& operand = placed.Operands[i];
                    if (operand.Kind == OperandKind::Virtual)
                    {
                        // The result is in its slot and nowhere else, whatever it was.
                        if (writes(operand.Access))
                        {
                            release(operand.Virtual);
                            m_Places[operand.Virtual].Stored = true;
                        }
                        operand = slot(operand.Virtual, operand.Access);
                    }
                }
                m_To.Instructions.push_back(placed);
                for (std::uint32_t at = 0; at < m_NamedCount; at++)
                {
                    if (!readAfter(m_Named[at]))
                    {
                        release(m_Named[at]);
                    }
                }
                return std::nullopt;
            }

            Problem host(const Instruction& instruction)
            {
                // A register made again is made where it is read, unless a home is where
                // it ends: it is nowhere until then, and needs to be nowhere.
                if (instruction.OperandCount > 0 && instruction.Operands[0].Kind == OperandKind::Virtual)
                {
                    const std::uint32_t made = instruction.Operands[0].Virtual;
                    if (isMade(made) && m_MadeBy[made] == m_Index && m_EndsIn[made] == NoHome)
                    {
                        m_Places[made].Stored = true;
                        return std::nullopt;
                    }
                }
                Instruction placed = instruction;
                vacateWritten(instruction);
                // Where else it may go on has what is live there in its slot: before the
                // instruction, which writes nothing where it goes there.
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    if (instruction.Operands[i].Kind == OperandKind::Label)
                    {
                        settle(instruction.Operands[i].Label);
                    }
                }
                if (instruction.Landing != NoLabel)
                {
                    settle(instruction.Landing);
                }
                for (std::uint32_t at = 0; at < m_NamedCount; at++)
                {
                    // What is in its slot alone is the instruction's operand there.
                    if (isSlotBound(m_Named[at]))
                    {
                        if (m_Read[at] && !m_Places[m_Named[at]].Stored)
                        {
                            return std::format("v{} is read, and is nowhere", m_Named[at]);
                        }
                        continue;
                    }
                    if (Problem problem = m_Written[at] ? own(m_Named[at], m_Read[at]) : load(m_Named[at]))
                    {
                        return problem;
                    }
                }
                for (std::uint32_t i = 0; i < placed.OperandCount; i++)
                {
                    Operand& operand = placed.Operands[i];
                    if (operand.Kind == OperandKind::Virtual)
                    {
                        operand = isSlotBound(operand.Virtual) ? slot(operand.Virtual, operand.Access) : hostOperand(m_Places[operand.Virtual].Register, operand.Access);
                    }
                    else if (operand.Kind == OperandKind::Memory)
                    {
                        forEachAddressing(operand.Memory, [&](AddressRegister& address)
                        {
                            if (address.Virtual)
                            {
                                address = { .Virtual = false, .Host = m_Places[address.Number].Register, .Number = 0 };
                            }
                        });
                    }
                }
                m_To.Instructions.push_back(placed);
                finish();
                return std::nullopt;
            }

            using KindAllocation = Problem (Allocation::*)(const Instruction&);

            // In InstructionKind's order.
            static constexpr std::array<KindAllocation, InstructionKindCount> KindTable = { &Allocation::copy, &Allocation::marker, &Allocation::call, &Allocation::unchanged, &Allocation::host, &Allocation::label };

            const Block& m_From;
            const Host& m_Host;
            const Liveness& m_Liveness;
            // Whether a value is written in the home it ends in.
            bool m_Targeted;
            // Whether a value stays in a register a call keeps across the call.
            bool m_Kept;
            // Whether a value may be in a home it does not end in.
            bool m_Borrowed;
            // Whether a copy of a value is of its bits alone.
            bool m_Narrowed;
            Block& m_To;
            Builder m_Out;
            std::vector<Place>& m_Places;
            // By an instruction's number: the first call at or after it, or none.
            std::vector<std::uint32_t>& m_NextCall;
            // By a virtual register's number: the home its first copy to one is to, by the
            // home's number, or NoHome.
            std::vector<std::uint32_t>& m_EndsIn;
            // By a virtual register's number: the instruction that makes it again, of those
            // findMakers finds, or NoMaker; and whether its slot holds it, once stored.
            std::vector<std::uint32_t>& m_MadeBy;
            std::vector<bool>& m_Slotted;
            // For each register class, the virtual register in each of its temporaries.
            std::array<std::vector<std::uint32_t>, RegisterClassCount>& m_Occupants;
            // The virtual registers that are homes; and those each visits, as they were
            // when it began.
            std::vector<std::uint32_t>& m_Aliases;
            std::vector<std::uint32_t>& m_Visited;
            std::uint32_t m_SlotCount = 0;
            // The instruction being placed, and what it names.
            std::uint32_t m_Index = 0;
            std::uint32_t m_Operation = NoOperation;
            std::array<std::uint32_t, MaxNamedCount> m_Named{};
            std::array<bool, MaxNamedCount> m_Read{};
            std::array<bool, MaxNamedCount> m_Written{};
            std::uint32_t m_NamedCount = 0;
        };
    }

    std::expected<Placed, Failure> allocate(const Block& block, const Host& host, const Liveness& liveness, AllocationChoices choices)
    {
        Placed placed{ .Code = { .Start = block.Start, .Registers = block.Registers, .Instructions = {}, .Markers = block.Markers, .Calls = block.Calls, .Stops = block.Stops, .Truths = block.Truths, .LabelCount = block.LabelCount }, .SlotCount = 0 };
        placed.Code.Instructions.reserve(block.Instructions.size());
        thread_local AllocationScratch s_Scratch;
        Allocation allocation(block, host, liveness, choices, placed.Code, s_Scratch);
        if (std::optional<Failure> failure = allocation.run())
        {
            return std::unexpected(std::move(*failure));
        }
        placed.SlotCount = allocation.slotCount();
        return placed;
    }
}
