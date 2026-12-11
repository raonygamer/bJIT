#include "lower/Liveness.hpp"

#include <algorithm>
#include <cstddef>

namespace bjit::lower
{
    namespace
    {
        // The bit of the home that reg is, or none where it is no home or one past the
        // mask's bits.
        std::uint64_t homeBit(const Host& host, HostRegister reg)
        {
            const std::uint8_t index = homeIndex(host, reg);
            return index != NoHomeIndex && index < Liveness::MaskBits ? std::uint64_t{ 1 } << index : 0;
        }

        // Every home's bit.
        std::uint64_t everyHome(const Host& host)
        {
            const std::size_t count = std::min(host.Homes.size(), Liveness::MaskBits);
            return count == Liveness::MaskBits ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << count) - 1;
        }

        // The homes a call of the host's functions may change.
        std::uint64_t clobberedHomes(const Host& host)
        {
            std::uint64_t changed = 0;
            const std::size_t count = std::min(host.Homes.size(), Liveness::MaskBits);
            for (std::size_t index = 0; index < count; index++)
            {
                if (host.Clobbered(host.Homes[index].Register))
                {
                    changed |= std::uint64_t{ 1 } << index;
                }
            }
            return changed;
        }

        // The last instruction, in the block's order, that reads each virtual register: as
        // an operand, or as the register that addresses an operand's memory.
        void lastReads(const Block& block, std::vector<std::uint32_t>& last)
        {
            last.assign(block.Registers.size(), NeverRead);
            for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
            {
                const Instruction& instruction = block.Instructions[index];
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Virtual && reads(operand.Access))
                    {
                        last[operand.Virtual] = index;
                    }
                    else if (operand.Kind == OperandKind::Memory)
                    {
                        forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                        {
                            if (address.Virtual)
                            {
                                last[address.Number] = index;
                            }
                        });
                    }
                }
                if (instruction.FlagsRead != NoRegister)
                {
                    last[instruction.FlagsRead] = index;
                }
            }
        }

        // The virtual registers live where each label is, by the ways through the block,
        // walked backward as the homes are.
        void labelLiveness(const Block& block, Liveness& found)
        {
            const std::size_t words = (block.Registers.size() + Liveness::MaskBits - 1) / Liveness::MaskBits;
            found.LabelWords = words;
            found.AtLabel.assign(block.LabelCount * words, 0);
            // Kept from block to block.
            thread_local std::vector<std::uint64_t> s_Live;
            std::vector<std::uint64_t>& live = s_Live;
            live.assign(words, 0);
            const auto set = [&](std::uint32_t reg, bool value)
            {
                const std::uint64_t bit = std::uint64_t{ 1 } << reg % Liveness::MaskBits;
                std::uint64_t& word = live[reg / Liveness::MaskBits];
                word = value ? word | bit : word & ~bit;
            };
            const auto join = [&](std::uint32_t label)
            {
                for (std::size_t word = 0; label < block.LabelCount && word < words; word++)
                {
                    live[word] |= found.AtLabel[label * words + word];
                }
            };
            for (std::size_t index = block.Instructions.size(); index-- > 0;)
            {
                const Instruction& instruction = block.Instructions[index];
                if (instruction.Kind == InstructionKind::Exit && instruction.Condition == ExitCondition::Always)
                {
                    std::ranges::fill(live, 0);
                }
                if (instruction.Kind == InstructionKind::Label && instruction.Detail < block.LabelCount)
                {
                    std::ranges::copy(live, found.AtLabel.begin() + static_cast<std::ptrdiff_t>(instruction.Detail * words));
                }
                // What it only writes is not live before it; what it reads is, and so is
                // what is live where else it may go on, with nothing it writes written.
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Virtual && operand.Access == Access::Write)
                    {
                        set(operand.Virtual, false);
                    }
                }
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Virtual && reads(operand.Access))
                    {
                        set(operand.Virtual, true);
                    }
                    else if (operand.Kind == OperandKind::Memory)
                    {
                        forEachAddressing(operand.Memory, [&](const AddressRegister& address)
                        {
                            if (address.Virtual)
                            {
                                set(address.Number, true);
                            }
                        });
                    }
                    else if (operand.Kind == OperandKind::Label)
                    {
                        join(operand.Label);
                    }
                }
                if (instruction.FlagsRead != NoRegister)
                {
                    set(instruction.FlagsRead, true);
                }
                if (instruction.Landing != NoLabel)
                {
                    join(instruction.Landing);
                }
            }
        }
    }

    Liveness liveness(const Block& block, const Host& host, bool stopped)
    {
        Liveness found;
        liveness(block, host, stopped, found);
        return found;
    }

    void liveness(const Block& block, const Host& host, bool stopped, Liveness& found)
    {
        const std::size_t count = block.Instructions.size();
        lastReads(block, found.LastRead);
        found.HomesAfter.assign(count, 0);
        labelLiveness(block, found);
        const std::uint64_t every = everyHome(host);
        const std::uint64_t clobbered = clobberedHomes(host);
        // The homes live where each label is, known before any jump to it is reached:
        // the walk is backward, and jumps go forward. Kept from block to block.
        thread_local std::vector<std::uint64_t> s_AtLabel;
        std::vector<std::uint64_t>& atLabel = s_AtLabel;
        atLabel.assign(block.LabelCount, 0);
        std::uint64_t live = 0;
        for (std::size_t index = count; index-- > 0;)
        {
            const Instruction& instruction = block.Instructions[index];
            std::uint64_t read = 0;
            std::uint64_t written = 0;
            // Where else the block may go on from the instruction.
            std::uint64_t elsewhere = 0;
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (operand.Kind == OperandKind::Host)
                {
                    read |= reads(operand.Access) ? homeBit(host, operand.Host) : 0;
                    written |= writes(operand.Access) ? homeBit(host, operand.Host) : 0;
                }
                else if (operand.Kind == OperandKind::Label && operand.Label < atLabel.size())
                {
                    elsewhere |= atLabel[operand.Label];
                }
            }
            // Where a fault leaves it for, before it writes anything: what is live there
            // is live before it, not after.
            const std::uint64_t landing = instruction.Landing != NoLabel && instruction.Landing < atLabel.size() ? atLabel[instruction.Landing] : 0;
            // After it, whichever way the block goes on.
            found.HomesAfter[index] = live | elsewhere;
            if (instruction.Kind == InstructionKind::Exit)
            {
                // The next block is entered with every home where the exit is by a
                // linked jump, to a computed address, by a call or a return, and a fault's
                // landing stores them, but where stopped; any other leaves by the context.
                const bool stops = stopped && instruction.Exit == ExitCode::Faulted;
                read = !stops && (instruction.Exit == ExitCode::Linked || instruction.Exit == ExitCode::Indirect || instruction.Exit >= ExitCode::Call) ? every : 0;
                // Nothing after an exit always taken is on its way.
                if (instruction.Condition == ExitCondition::Always)
                {
                    live = 0;
                }
            }
            else if (instruction.Kind == InstructionKind::Marker)
            {
                const Marker& marker = block.Markers[instruction.Detail];
                read = marker.Hooked || marker.Watched ? every : 0;
            }
            else if (instruction.Kind == InstructionKind::Call)
            {
                written = clobbered;
            }
            else if (instruction.Kind == InstructionKind::Label && instruction.Detail < atLabel.size())
            {
                atLabel[instruction.Detail] = live;
            }
            live = ((live & ~written) | read) | elsewhere | landing;
        }
    }
}
