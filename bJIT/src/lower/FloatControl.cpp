#include "lower/FloatControl.hpp"

#include "lower/Builder.hpp"

#include <array>
#include <cstddef>
#include <utility>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        bool never(const Block&, const Instruction&)
        {
            return false;
        }

        // A call whose handler needs them, as Cover has it.
        bool whereCalled(const Block& block, const Instruction& instruction)
        {
            return block.Calls[instruction.Detail].HostControls;
        }

        // Whether an exit of each code leaves by the stubs' leave, which takes the host's
        // control values as they are, in ExitCode's order. A linked one and one to a
        // computed address leave with the guest's in their homes, where the boundary has
        // them.
        constexpr std::array<bool, ExitCodeCount> LeavesTable = { true, true, false, false, true, true };

        // An exit taken where a call ended the block has the values the call was given.
        bool whereLeft(const Block&, const Instruction& instruction)
        {
            return instruction.Condition == ExitCondition::Always && LeavesTable[static_cast<std::size_t>(instruction.Exit)];
        }

        // Whether an instruction of each kind runs host code that needs the host's own
        // control values, in InstructionKind's order. An instruction of the host's that a
        // form expands to does not: the forms so far are of integers.
        constexpr std::array<bool (*)(const Block&, const Instruction&), InstructionKindCount> NeedsHostTable = { &never, &never, &whereCalled, &whereLeft, &never, &never };

        Operand ownValue(const Host& host, const Home& control)
        {
            return memoryOperand(hostMemory(host.Context, static_cast<std::int32_t>(control.Offset), control.Size), Access::Read);
        }
    }

    void writeControls(Block& block, const Host& host)
    {
        std::vector<Instruction> instructions = std::exchange(block.Instructions, {});
        block.Instructions.reserve(instructions.size() * 3);
        Builder out(block);
        for (const Instruction& instruction : instructions)
        {
            if (NeedsHostTable[static_cast<std::size_t>(instruction.Kind)](block, instruction))
            {
                out.copy(hostOperand(host.VectorControl.Register, Access::Write), ownValue(host, host.VectorControl), instruction.Operation);
                out.copy(hostOperand(host.FloatControl.Register, Access::Write), ownValue(host, host.FloatControl), instruction.Operation);
            }
            block.Instructions.push_back(instruction);
        }
    }
}
