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
        bool never(const Instruction&)
        {
            return false;
        }

        bool always(const Instruction&)
        {
            return true;
        }

        bool whereAlwaysTaken(const Instruction& instruction)
        {
            return instruction.Condition == ExitCondition::Always;
        }

        // Whether an instruction of each kind runs host code that needs the host's own
        // control values, in InstructionKind's order. An instruction of the host's that a
        // form expands to does not: the forms so far are of integers.
        constexpr std::array<bool (*)(const Instruction&), InstructionKindCount> NeedsHostTable = { &never, &never, &always, &whereAlwaysTaken, &never };

        Operand ownValue(const Host& host, const Home& control)
        {
            return memoryOperand({ .Base = host.Context, .Displacement = static_cast<std::int32_t>(control.Offset), .Size = control.Size }, Access::Read);
        }
    }

    void writeControls(Block& block, const Host& host)
    {
        std::vector<Instruction> instructions = std::exchange(block.Instructions, {});
        block.Instructions.reserve(instructions.size() * 3);
        Builder out(block);
        for (const Instruction& instruction : instructions)
        {
            if (NeedsHostTable[static_cast<std::size_t>(instruction.Kind)](instruction))
            {
                out.copy(hostOperand(host.VectorControl.Register, Access::Write), ownValue(host, host.VectorControl), instruction.Operation);
                out.copy(hostOperand(host.FloatControl.Register, Access::Write), ownValue(host, host.FloatControl), instruction.Operation);
            }
            block.Instructions.push_back(instruction);
        }
    }
}
