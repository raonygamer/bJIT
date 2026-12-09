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
            const std::size_t count = std::min(host.Homes.size(), Liveness::MaskBits);
            for (std::size_t index = 0; index < count; index++)
            {
                if (host.Homes[index].Register == reg)
                {
                    return std::uint64_t{ 1 } << index;
                }
            }
            return 0;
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
        std::vector<std::uint32_t> lastReads(const Block& block)
        {
            std::vector<std::uint32_t> last(block.Registers.size(), NeverRead);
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
                    else if (operand.Kind == OperandKind::Memory && operand.Memory.Base.Virtual)
                    {
                        last[operand.Memory.Base.Number] = index;
                    }
                }
                if (instruction.FlagsRead != NoRegister)
                {
                    last[instruction.FlagsRead] = index;
                }
            }
            return last;
        }
    }

    Liveness liveness(const Block& block, const Host& host)
    {
        const std::size_t count = block.Instructions.size();
        Liveness found{ .LastRead = lastReads(block), .HomesAfter = std::vector<std::uint64_t>(count, 0) };
        const std::uint64_t every = everyHome(host);
        const std::uint64_t clobbered = clobberedHomes(host);
        // The homes live where each label is, known before any jump to it is reached:
        // the walk is backward, and jumps go forward.
        std::vector<std::uint64_t> atLabel(block.LabelCount, 0);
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
            if (instruction.Landing != NoLabel && instruction.Landing < atLabel.size())
            {
                elsewhere |= atLabel[instruction.Landing];
            }
            // After it, whichever way the block goes on.
            found.HomesAfter[index] = live | elsewhere;
            if (instruction.Kind == InstructionKind::Exit)
            {
                // The next block is entered with every home where the exit is by a
                // linked jump or to a computed address; any other leaves by the context.
                read = instruction.Exit == ExitCode::Linked || instruction.Exit == ExitCode::Indirect ? every : 0;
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
            live = ((live & ~written) | read) | elsewhere;
        }
        return found;
    }
}
