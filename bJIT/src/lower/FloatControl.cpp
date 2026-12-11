#include "lower/FloatControl.hpp"

#include "lower/Builder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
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

        // Whether an exit of each code needs the host's control values, in ExitCode's
        // order: one by the stubs' leave, which loads them itself, but one as recorded,
        // whose code calls the host's first. A linked one, one to a computed address, a
        // call, a return and a fault's by the stubs' exit leave with the guest's in their
        // homes, where the boundary has them. Without left, every one by the stubs' leave.
        constexpr std::array<bool, ExitCodeCount> LeavesTable = { true, false, false, false, false, false, false, false, false, false };
        constexpr std::array<bool, ExitCodeCount> UnleftTable = { true, true, false, false, true, true, false, false, false, false };

        // An exit taken where a call ended the block has the values the call was given.
        template <bool Left>
        bool whereLeft(const Block&, const Instruction& instruction)
        {
            return instruction.Condition == ExitCondition::Always && (Left ? LeavesTable : UnleftTable)[static_cast<std::size_t>(instruction.Exit)];
        }

        // Whether an instruction of each kind runs host code that needs the host's own
        // control values, in InstructionKind's order. An instruction of the host's that a
        // form expands to does not: the forms so far are of integers.
        constexpr std::array<bool (*)(const Block&, const Instruction&), InstructionKindCount> NeedsHostTable = { &never, &never, &whereCalled, &whereLeft<false>, &never, &never };
        constexpr std::array<bool (*)(const Block&, const Instruction&), InstructionKindCount> NeedsHostLeftTable = { &never, &never, &whereCalled, &whereLeft<true>, &never, &never };

        Operand ownValue(const Host& host, const Home& control)
        {
            return memoryOperand(hostMemory(host.Context, static_cast<std::int32_t>(control.Offset), control.Size), Access::Read);
        }
    }

    void writeControls(Block& block, const Host& host, bool known, bool left)
    {
        const auto& needsHost = left ? NeedsHostLeftTable : NeedsHostTable;

        // Where control values are written: before which instruction, and a bit for each
        // control register written there. Found first, so that a block that needs none
        // stays as it is, and one that does is built once at its size.
        struct Write
        {
            std::uint32_t Before;
            std::uint8_t Controls;
        };

        thread_local std::vector<Write> s_Writes;
        std::vector<Write>& writes = s_Writes;
        writes.clear();
        // Whether each control register is known to hold the host's own value here: by
        // the block's order, from the load of it.
        const std::array<const Home*, 2> controls = { &host.VectorControl, &host.FloatControl };
        std::array<bool, 2> own = { false, false };
        for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
        {
            const Instruction& instruction = block.Instructions[index];
            // What may be reached from elsewhere, and what runs code that is not the
            // block's, a hook's or what is written over a patch point: nothing is known
            // after it.
            if (instruction.Kind == InstructionKind::Label || instruction.Kind == InstructionKind::Marker)
            {
                own = { false, false };
            }
            if (needsHost[static_cast<std::size_t>(instruction.Kind)](block, instruction))
            {
                std::uint8_t written = 0;
                for (std::size_t i = 0; i < controls.size(); i++)
                {
                    if (!known || !own[i])
                    {
                        written |= static_cast<std::uint8_t>(1u << i);
                        own[i] = true;
                    }
                }
                if (written != 0)
                {
                    writes.push_back({ .Before = index, .Controls = written });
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
        }
        if (writes.empty())
        {
            return;
        }
        std::vector<Instruction> instructions = std::exchange(block.Instructions, {});
        block.Instructions.reserve(instructions.size() + writes.size() * controls.size());
        Builder out(block);
        auto write = writes.begin();
        for (std::uint32_t index = 0; index < instructions.size(); index++)
        {
            const Instruction& instruction = instructions[index];
            if (write != writes.end() && write->Before == index)
            {
                for (std::size_t i = 0; i < controls.size(); i++)
                {
                    if ((write->Controls & (1u << i)) != 0)
                    {
                        out.copy(hostOperand(controls[i]->Register, Access::Write), ownValue(host, *controls[i]), instruction.Operation);
                    }
                }
                ++write;
            }
            block.Instructions.push_back(instruction);
        }
    }
}
