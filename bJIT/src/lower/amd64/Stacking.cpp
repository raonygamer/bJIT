#include "lower/amd64/Stacking.hpp"

#include "lower/Builder.hpp"
#include "lower/amd64/Instruction.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        // The bits of an f80, which the stack's pushes and pops are of.
        constexpr std::uint8_t FloatWidth = 80;
        // Of the stack's instructions that name no operand.
        constexpr std::uint8_t NoWidth = 0;

        // For each instruction of x87 values, by its code, the stack's instruction that
        // computes it: one that takes the values read off the top, the last read at the
        // top, and leaves the value written there. Code::Count for every other.
        constexpr std::array<Code, CodeCount> makeStackTable() noexcept
        {
            std::array<Code, CodeCount> table{};
            table.fill(Code::Count);
            table[codeOf(Code::AddFloat)] = Code::AddStack;
            table[codeOf(Code::SubtractFloat)] = Code::SubtractStack;
            table[codeOf(Code::MultiplyFloat)] = Code::MultiplyStack;
            table[codeOf(Code::DivideFloat)] = Code::DivideStack;
            table[codeOf(Code::SquareRootFloat)] = Code::SquareRootStack;
            return table;
        }

        constexpr auto StackTable = makeStackTable();

        // The stack's instruction for one of the block's, where it is of x87 values that
        // have their slots.
        Code stackOf(const Instruction& instruction) noexcept
        {
            if (instruction.Kind != InstructionKind::Host || instruction.Code >= CodeCount)
            {
                return Code::Count;
            }
            const auto isSlot = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Slot;
            };
            // One with a value that has no slot stays, for the verifier to name.
            return std::all_of(instruction.Operands.begin(), instruction.Operands.begin() + instruction.OperandCount, isSlot) ? StackTable[instruction.Code] : Code::Count;
        }
    }

    void stack(Block& block)
    {
        std::vector<Instruction> instructions = std::exchange(block.Instructions, {});
        block.Instructions.reserve(instructions.size());
        Builder out(block);
        for (const Instruction& instruction : instructions)
        {
            const Code computed = stackOf(instruction);
            if (computed == Code::Count)
            {
                block.Instructions.push_back(instruction);
                continue;
            }
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (reads(operand.Access))
                {
                    out.host(codeOf(Code::PushFloat), FloatWidth, { slotOperand(operand.Slot, Access::Read) }, instruction.Operation);
                }
            }
            out.host(codeOf(computed), NoWidth, {}, instruction.Operation);
            for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
            {
                const Operand& operand = instruction.Operands[i];
                if (writes(operand.Access))
                {
                    out.host(codeOf(Code::PopFloat), FloatWidth, { slotOperand(operand.Slot, Access::Write) }, instruction.Operation);
                }
            }
        }
    }
}
