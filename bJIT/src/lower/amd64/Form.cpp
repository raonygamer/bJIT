#include "lower/amd64/Form.hpp"

#include "lower/amd64/Instruction.hpp"

#include <cstddef>
#include <cstdint>

namespace bjit::lower::amd64
{
    namespace
    {
        // What a form costs: the instructions it expands to.
        constexpr std::uint32_t OneInstruction = 1;
        constexpr std::uint32_t TwoInstructions = 2;
        constexpr std::uint32_t ThreeInstructions = 3;

        // The widths amd64 computes in: a write of the narrower clears the register's other
        // bits.
        constexpr std::uint8_t HalfWidth = 32;
        constexpr std::uint8_t FullWidth = 64;

        // The bits an instruction computes a value of type in: a type narrower than 32
        // bits is computed in 32, and narrowed after where the instruction leaves bits
        // above its own.
        constexpr std::uint8_t computedWidth(bil::Type type) noexcept
        {
            return bil::bitWidth(type) > HalfWidth ? FullWidth : HalfWidth;
        }

        const bil::Slot& slotOf(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Layout->slot(static_cast<std::uint32_t>(source.Code.Operations[index].Immediate));
        }

        // The operation's result, in a new virtual register.
        std::uint32_t define(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = target.Out.add(source.Code.Operations[index].DataType);
            target.RegisterOf[index] = result;
            return result;
        }

        Operand operandOf(const CoverSource& source, std::uint32_t index, std::uint32_t operand, const CoverTarget& target)
        {
            return virtualOperand(target.RegisterOf[source.Code.Operations[index].Operands[operand]], Access::Read);
        }

        // Zero-extends reg from its type's bits, after an instruction that computed it in
        // more.
        void narrow(Builder& out, std::uint32_t reg, bil::Type type, std::uint32_t index)
        {
            const unsigned width = bil::bitWidth(type);
            if (width < computedWidth(type))
            {
                out.host(codeOf(Code::MovZeroExtend), static_cast<std::uint8_t>(width), { virtualOperand(reg, Access::Write), virtualOperand(reg, Access::Read) }, index);
            }
        }

        template <bil::TypeMask Types>
        bool computes(const CoverSource& source, std::uint32_t index)
        {
            return bil::isIn(source.Code.Operations[index].DataType, Types);
        }

        // Whether the operation's slot is of an integer type: an i1's is a bit of a byte.
        bool accessesInteger(const CoverSource& source, std::uint32_t index)
        {
            return bil::isIn(slotOf(source, index).DataType, bil::IntegerTypeMask);
        }

        // mov, of the 32 bits that hold the constant where they do: the write clears the
        // register's other 32.
        void expandConstant(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint64_t value = source.Code.Operations[index].Immediate;
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::Mov), value > UINT32_MAX ? FullWidth : HalfWidth, { virtualOperand(result, Access::Write), immediateOperand(static_cast<std::int64_t>(value)) }, index);
        }

        Memory homeOf(const CoverSource& source, const bil::Slot& slot)
        {
            return { .Base = source.Target.Context, .Displacement = static_cast<std::int32_t>(slot.Home.Offset), .Size = static_cast<std::uint8_t>(bil::bitWidth(slot.DataType) / 8) };
        }

        // mov from the slot's home, or movzx where it is narrower than a register write.
        void expandGetState(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const unsigned width = bil::bitWidth(slot.DataType);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(width < NarrowestRegisterWrite ? Code::MovZeroExtend : Code::Mov), static_cast<std::uint8_t>(width), { virtualOperand(result, Access::Write), memoryOperand(homeOf(source, slot), Access::Read) }, index);
        }

        // mov to the slot's home, of the slot's bits.
        void expandSetState(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            target.Out.host(codeOf(Code::Mov), static_cast<std::uint8_t>(bil::bitWidth(slot.DataType)), { memoryOperand(homeOf(source, slot), Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // The result becomes operand 0, then itself and operand 1 by Instruction, narrowed
        // where Carries: where the instruction may leave bits above a narrow type's.
        template <Code Instruction, bool Carries>
        void expandBinary(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Instruction), computedWidth(type), { virtualOperand(result, Access::ReadWrite), operandOf(source, index, 1, target) }, index);
            if (Carries)
            {
                narrow(target.Out, result, type, index);
            }
        }

        template <Code Instruction>
        void expandUnary(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Instruction), computedWidth(type), { virtualOperand(result, Access::ReadWrite) }, index);
            narrow(target.Out, result, type, index);
        }

        // An i1's complement: its one bit, flipped.
        void expandNotBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::Xor), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(1) }, index);
        }

        constexpr Form ConstantFormTable[] = { { "mov immediate", OneInstruction, &computes<bil::BitTypeMask>, &expandConstant } };
        constexpr Form GetStateFormTable[] = { { "mov from home", OneInstruction, &accessesInteger, &expandGetState } };
        constexpr Form SetStateFormTable[] = { { "mov to home", OneInstruction, &accessesInteger, &expandSetState } };
        constexpr Form AddFormTable[] = { { "add", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandBinary<Code::Add, true> } };
        constexpr Form SubFormTable[] = { { "sub", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandBinary<Code::Sub, true> } };
        // Of values zero-extended, and of i1s, these leave no bit above the type's.
        constexpr Form AndFormTable[] = { { "and", TwoInstructions, &computes<bil::BitTypeMask>, &expandBinary<Code::And, false> } };
        constexpr Form OrFormTable[] = { { "or", TwoInstructions, &computes<bil::BitTypeMask>, &expandBinary<Code::Or, false> } };
        constexpr Form XorFormTable[] = { { "xor", TwoInstructions, &computes<bil::BitTypeMask>, &expandBinary<Code::Xor, false> } };
        constexpr Form NotFormTable[] = {
            { "not", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandUnary<Code::Not> },
            { "xor 1", TwoInstructions, &computes<bil::maskOf(bil::Type::I1)>, &expandNotBit }
        };
        constexpr Form NegFormTable[] = { { "neg", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandUnary<Code::Neg> } };

        constexpr FormTable makeTable() noexcept
        {
            FormTable table{};
            const auto at = [&](bil::Opcode code) -> std::span<const Form>&
            {
                return table[static_cast<std::size_t>(code)];
            };
            at(bil::Opcode::Const) = ConstantFormTable;
            at(bil::Opcode::GetState) = GetStateFormTable;
            at(bil::Opcode::SetState) = SetStateFormTable;
            at(bil::Opcode::Add) = AddFormTable;
            at(bil::Opcode::Sub) = SubFormTable;
            at(bil::Opcode::And) = AndFormTable;
            at(bil::Opcode::Or) = OrFormTable;
            at(bil::Opcode::Xor) = XorFormTable;
            at(bil::Opcode::Not) = NotFormTable;
            at(bil::Opcode::Neg) = NegFormTable;
            return table;
        }

        constexpr FormTable Table = makeTable();
    }

    const FormTable& forms() noexcept
    {
        return Table;
    }
}
