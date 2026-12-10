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
        // control values as they are, in ExitCode's order. A linked one, one to a
        // computed address, a call, a return and a fault's by the stubs' exit leave with
        // the guest's in their homes, where the boundary has them.
        constexpr std::array<bool, ExitCodeCount> LeavesTable = { true, true, false, false, true, true, false, false, false, false };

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

    void writeControls(Block& block, const Host& host, bool known)
    {
        std::vector<Instruction> instructions = std::exchange(block.Instructions, {});
        block.Instructions.reserve(instructions.size() * 3);
        Builder out(block);
        // Whether each control register is known to hold the host's own value here: by
        // the block's order, from the load of it.
        const std::array<const Home*, 2> controls = { &host.VectorControl, &host.FloatControl };
        std::array<bool, 2> own = { false, false };
        for (const Instruction& instruction : instructions)
        {
            // What may be reached from elsewhere, and what runs code that is not the
            // block's, a hook's or what is written over a patch point: nothing is known
            // after it.
            if (instruction.Kind == InstructionKind::Label || instruction.Kind == InstructionKind::Marker)
            {
                own = { false, false };
            }
            if (NeedsHostTable[static_cast<std::size_t>(instruction.Kind)](block, instruction))
            {
                for (std::size_t i = 0; i < controls.size(); i++)
                {
                    if (!known || !own[i])
                    {
                        out.copy(hostOperand(controls[i]->Register, Access::Write), ownValue(host, *controls[i]), instruction.Operation);
                        own[i] = true;
                    }
                }
            }
            // A copy that writes one leaves it what the copy says: the guest's, as
            // Boundary's are. A call leaves both as it found them, by the host's
            // convention.
            if (instruction.Kind == InstructionKind::Copy && instruction.Operands[0].Kind == OperandKind::Host)
            {
                for (std::size_t i = 0; i < controls.size(); i++)
                {
                    own[i] = own[i] && instruction.Operands[0].Host != controls[i]->Register;
                }
            }
            block.Instructions.push_back(instruction);
        }
    }
}
