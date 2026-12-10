#include "lower/amd64/StackKeeping.hpp"

#include "lower/Builder.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        // The bits of an f80, which the stack's pushes and pops of one are of.
        constexpr std::uint8_t FloatWidth = 80;
        // The bits of an f32, the narrower of the two the stack exchanges with memory.
        constexpr std::uint8_t SingleWidth = 32;
        // Of the stack's instructions that name no operand, and of the number of one of
        // its registers.
        constexpr std::uint8_t NoWidth = 0;
        constexpr std::uint8_t NumberWidth = 8;
        // No slot: of Stacking's own, none yet; and of a register of the stack, that
        // what it holds is nothing's value.
        constexpr std::uint32_t NoSlot = UINT32_MAX;
        // The most registers one instruction of x87 values pushes before it pops any.
        constexpr std::size_t MostPushed = 2;

        bool isSlot(const Operand& operand) noexcept
        {
            return operand.Kind == OperandKind::Slot;
        }

        bool isGeneral(const Operand& operand) noexcept
        {
            return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::General;
        }

        bool isVector(const Operand& operand) noexcept
        {
            return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::Vector;
        }

        bool namesLabel(const Instruction& instruction) noexcept
        {
            const auto isLabel = [](const Operand& operand)
            {
                return operand.Kind == OperandKind::Label;
            };
            return instruction.Landing != NoLabel || std::any_of(instruction.Operands.begin(), instruction.Operands.begin() + instruction.OperandCount, isLabel);
        }

        // Whether every instruction that names a label is before it: the block's order is
        // then the order anything in it runs in.
        bool goesForward(const Block& block)
        {
            std::vector<bool> bound(block.LabelCount, false);
            const auto isBound = [&](std::uint32_t label)
            {
                return label < bound.size() && bound[label];
            };
            for (const Instruction& instruction : block.Instructions)
            {
                if (instruction.Kind == InstructionKind::Label)
                {
                    if (instruction.Detail < bound.size())
                    {
                        bound[instruction.Detail] = true;
                    }
                    continue;
                }
                if (instruction.Landing != NoLabel && isBound(instruction.Landing))
                {
                    return false;
                }
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    if (instruction.Operands[i].Kind == OperandKind::Label && isBound(instruction.Operands[i].Label))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // Makes the stack's instructions of one block's instructions of x87 values, with
        // what the stack holds from one to the next.
        class KeptStacking
        {
        public:
            KeptStacking(Block& block, std::uint32_t& slots) :
                m_Block(block),
                m_Out(block),
                m_Slots(slots),
                m_Read(slots, 0)
            {
            }

            void run();

        private:
            // Whether an instruction at from or after it reads the slot.
            bool isRead(std::uint32_t slot, std::uint32_t from) const noexcept
            {
                return slot < m_Read.size() && m_Read[slot] > from;
            }

            // Whether nothing reads the slot's value after this instruction: none reads
            // the slot, or this one writes it.
            bool isLast(std::uint32_t slot, std::uint32_t written) const noexcept
            {
                return slot == written || !isRead(slot, m_Index + 1);
            }

            // How far below the top the slot's value is, where it is on the stack.
            std::optional<std::uint32_t> depthOf(std::uint32_t slot) const noexcept
            {
                for (std::size_t depth = 0; depth < m_Stack.size(); depth++)
                {
                    if (m_Stack[m_Stack.size() - 1 - depth] == slot)
                    {
                        return static_cast<std::uint32_t>(depth);
                    }
                }
                return std::nullopt;
            }

            bool isTop(std::uint32_t slot) const noexcept
            {
                return !m_Stack.empty() && m_Stack.back() == slot;
            }

            bool isBelowTop(std::uint32_t slot) const noexcept
            {
                return m_Stack.size() >= 2 && m_Stack[m_Stack.size() - 2] == slot;
            }

            void emit(Code code, std::uint32_t operation)
            {
                m_Out.host(codeOf(code), NoWidth, {}, operation);
            }

            // The slot's value pushed: a copy of its register where it is on the stack,
            // from its slot otherwise. What is pushed is no slot's.
            void push(std::uint32_t slot, std::uint32_t operation)
            {
                if (const std::optional<std::uint32_t> depth = depthOf(slot))
                {
                    m_Out.host(codeOf(Code::CopyStack), NumberWidth, { immediateOperand(*depth) }, operation);
                }
                else
                {
                    m_Out.host(codeOf(Code::PushFloat), FloatWidth, { slotOperand(slot, Access::Read) }, operation);
                }
                m_Stack.push_back(NoSlot);
            }

            // What the stack holds as the slot's value is that no more.
            void forget(std::uint32_t slot) noexcept
            {
                std::replace(m_Stack.begin(), m_Stack.end(), slot, NoSlot);
            }

            // The top, which an instruction has just left, is the slot's value.
            void make(std::uint32_t slot)
            {
                forget(slot);
                m_Stack.push_back(slot);
            }

            // The stack emptied: each value an instruction at from or after it reads is
            // popped into its slot, and the others dropped.
            void flush(std::uint32_t from, std::uint32_t operation)
            {
                while (!m_Stack.empty())
                {
                    const std::uint32_t slot = m_Stack.back();
                    if (slot != NoSlot && isRead(slot, from))
                    {
                        m_Out.host(codeOf(Code::PopFloat), FloatWidth, { slotOperand(slot, Access::Write) }, operation);
                    }
                    else
                    {
                        emit(Code::DropStack, operation);
                    }
                    m_Stack.pop_back();
                }
            }

            // Room for what an instruction pushes: the stack emptied where it has none.
            void room(std::uint32_t operation)
            {
                if (m_Stack.size() + MostPushed > host(false).StackDepth)
                {
                    flush(m_Index, operation);
                }
            }

            // Every register whose value nothing reads after this instruction dropped: the
            // top popped, and one below it made the top, which is popped.
            void sweep(std::uint32_t operation)
            {
                const auto isDead = [&](std::uint32_t slot)
                {
                    return slot == NoSlot || !isRead(slot, m_Index + 1);
                };
                for (;;)
                {
                    const auto dead = std::find_if(m_Stack.rbegin(), m_Stack.rend(), isDead);
                    if (dead == m_Stack.rend())
                    {
                        return;
                    }
                    const auto depth = static_cast<std::uint32_t>(dead - m_Stack.rbegin());
                    if (depth == 0)
                    {
                        emit(Code::DropStack, operation);
                    }
                    else
                    {
                        m_Out.host(codeOf(Code::ReplaceStack), NumberWidth, { immediateOperand(depth) }, operation);
                        *dead = m_Stack.back();
                    }
                    m_Stack.pop_back();
                }
            }

            // The slot of Stacking's own, the block's last from the first time it is
            // asked for.
            std::uint32_t scratch()
            {
                if (m_Scratch == NoSlot)
                {
                    m_Scratch = m_Slots++;
                }
                return m_Scratch;
            }

            // The value on top for an instruction that pops it: as it is there where it
            // is the top and nothing reads it after, pushed otherwise.
            void top(std::uint32_t slot, std::uint32_t operation)
            {
                if (!isTop(slot) || !isLast(slot, NoSlot))
                {
                    push(slot, operation);
                }
            }

            // The stack's instruction on the values read, the first below the second,
            // which leaves what it computes on top: in place where they are there so and
            // nothing reads them after, on copies otherwise.
            template <Code Computed>
            bool compute(const Instruction& instruction)
            {
                constexpr std::uint8_t Binary = 3;
                if (!std::all_of(instruction.Operands.begin(), instruction.Operands.begin() + instruction.OperandCount, isSlot))
                {
                    return false;
                }
                room(instruction.Operation);
                const std::uint32_t written = instruction.Operands[0].Slot;
                const std::uint32_t first = instruction.Operands[1].Slot;
                if (instruction.OperandCount == Binary)
                {
                    const std::uint32_t second = instruction.Operands[2].Slot;
                    const bool placed = first != second && isTop(second) && isBelowTop(first) && isLast(first, written) && isLast(second, written);
                    if (!placed)
                    {
                        push(first, instruction.Operation);
                        push(second, instruction.Operation);
                    }
                    emit(Computed, instruction.Operation);
                    m_Stack.pop_back();
                    m_Stack.pop_back();
                }
                else
                {
                    if (!isTop(first) || !isLast(first, written))
                    {
                        push(first, instruction.Operation);
                    }
                    emit(Computed, instruction.Operation);
                    m_Stack.pop_back();
                }
                make(written);
                return true;
            }

            // Operand 0 on top of operand 1, compared against it and popped, by an
            // instruction that leaves the flags. Operand 1 stays where it was the top, or
            // below an operand 0 nothing reads after; a copy of it is dropped.
            bool compare(const Instruction& instruction)
            {
                if (!isSlot(instruction.Operands[0]) || !isSlot(instruction.Operands[1]))
                {
                    return false;
                }
                room(instruction.Operation);
                const std::uint32_t first = instruction.Operands[0].Slot;
                const std::uint32_t second = instruction.Operands[1].Slot;
                const bool placed = first != second && isTop(first) && isBelowTop(second) && isLast(first, NoSlot);
                const bool under = first != second && isTop(second);
                if (!placed && !under)
                {
                    push(second, instruction.Operation);
                }
                if (!placed)
                {
                    push(first, instruction.Operation);
                }
                if (instruction.FlagsWritten != NoRegister)
                {
                    m_Out.leaving(instruction.FlagsWritten, codeOf(Code::CompareStack), NoWidth, {}, instruction.Operation);
                }
                else
                {
                    emit(Code::CompareStack, instruction.Operation);
                }
                m_Stack.pop_back();
                if (!placed && !under)
                {
                    emit(Code::DropStack, instruction.Operation);
                    m_Stack.pop_back();
                }
                return true;
            }

            // The integer stored to the slot of the value it becomes and pushed from
            // there, the value.
            bool convertInteger(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || !isGeneral(from))
                {
                    return false;
                }
                room(instruction.Operation);
                m_Out.host(codeOf(Code::Mov), instruction.Width, { slotOperand(to.Slot, Access::Write), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                m_Out.host(codeOf(Code::PushInteger), instruction.Width, { slotOperand(to.Slot, Access::Read) }, instruction.Operation);
                make(to.Slot);
                return true;
            }

            // The value popped truncated into Stacking's slot, and the register loaded
            // from there.
            bool truncate(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isGeneral(to) || !isSlot(from))
                {
                    return false;
                }
                room(instruction.Operation);
                const std::uint32_t held = scratch();
                top(from.Slot, instruction.Operation);
                m_Out.host(codeOf(Code::PopTruncated), instruction.Width, { slotOperand(held, Access::Write) }, instruction.Operation);
                m_Stack.pop_back();
                m_Out.host(codeOf(Code::Mov), instruction.Width, { hostOperand(to.Host, Access::Write), slotOperand(held, Access::Read) }, instruction.Operation);
                return true;
            }

            // The memory's f80 pushed, the value. Memory that names a landing is none of
            // this version's.
            bool load(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || from.Kind != OperandKind::Memory || instruction.Landing != NoLabel)
                {
                    return false;
                }
                room(instruction.Operation);
                m_Out.host(codeOf(Code::PushFloat), FloatWidth, { memoryOperand(from.Memory, Access::Read) }, instruction.Operation);
                make(to.Slot);
                return true;
            }

            // The value popped into the memory.
            bool store(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (to.Kind != OperandKind::Memory || !isSlot(from) || instruction.Landing != NoLabel)
                {
                    return false;
                }
                room(instruction.Operation);
                top(from.Slot, instruction.Operation);
                m_Out.host(codeOf(Code::PopFloat), FloatWidth, { memoryOperand(to.Memory, Access::Write) }, instruction.Operation);
                m_Stack.pop_back();
                return true;
            }

            // The f32 or f64 stored to the slot of the value it becomes and pushed from
            // there, the value.
            bool widen(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || !isVector(from))
                {
                    return false;
                }
                room(instruction.Operation);
                m_Out.host(codeOf(instruction.Width == SingleWidth ? Code::StoreSingle : Code::StoreDouble), instruction.Width, { slotOperand(to.Slot, Access::Write), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                m_Out.host(codeOf(Code::PushFloat), instruction.Width, { slotOperand(to.Slot, Access::Read) }, instruction.Operation);
                make(to.Slot);
                return true;
            }

            // The value popped as an f32 or an f64 into Stacking's slot, and the register
            // loaded from there.
            bool narrow(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isVector(to) || !isSlot(from))
                {
                    return false;
                }
                room(instruction.Operation);
                const std::uint32_t held = scratch();
                top(from.Slot, instruction.Operation);
                m_Out.host(codeOf(Code::PopFloat), instruction.Width, { slotOperand(held, Access::Write) }, instruction.Operation);
                m_Stack.pop_back();
                m_Out.host(codeOf(instruction.Width == SingleWidth ? Code::LoadSingle : Code::LoadDouble), instruction.Width, { hostOperand(to.Host, Access::Write), slotOperand(held, Access::Read) }, instruction.Operation);
                return true;
            }

            // The register stored whole to the value's slot, where the value is then:
            // nothing of the stack's.
            bool ofBits(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || !isVector(from))
                {
                    return false;
                }
                forget(to.Slot);
                m_Out.host(codeOf(Code::StoreVector), instruction.Width, { slotOperand(to.Slot, Access::Write), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                return true;
            }

            // Whether the stack is empty where the instruction is: one that is not the
            // block's own code, or after which the block may go on elsewhere, a marker a
            // hook or a watch may run at, and a copy of the stack itself, the guest's.
            bool needsEmpty(const Instruction& instruction) const
            {
                switch (instruction.Kind)
                {
                case InstructionKind::Copy:
                    return movesStack(instruction);
                case InstructionKind::Host:
                    return namesLabel(instruction);
                case InstructionKind::Marker:
                    return instruction.Detail >= m_Block.Markers.size() || m_Block.Markers[instruction.Detail].Hooked || m_Block.Markers[instruction.Detail].Watched;
                default:
                    return true;
                }
            }

            // An instruction that is not of x87 values stays, after the stack is emptied
            // where it needs that or reads in its slot a value the stack holds. A value
            // whose slot it writes is that slot's no more.
            void keep(const Instruction& instruction, bool emptied)
            {
                bool empties = emptied || needsEmpty(instruction);
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    empties = empties || (isSlot(operand) && reads(operand.Access) && depthOf(operand.Slot).has_value());
                }
                if (empties)
                {
                    flush(m_Index, instruction.Operation);
                }
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (isSlot(operand) && writes(operand.Access))
                    {
                        forget(operand.Slot);
                    }
                }
                m_Block.Instructions.push_back(instruction);
            }

            using Expansion = bool (KeptStacking::*)(const Instruction&);

            // What each instruction of x87 values becomes, by its code: none for every
            // other instruction.
            static constexpr std::array<Expansion, CodeCount> makeExpansionTable() noexcept
            {
                std::array<Expansion, CodeCount> table{};
                table[codeOf(Code::AddFloat)] = &KeptStacking::compute<Code::AddStack>;
                table[codeOf(Code::SubtractFloat)] = &KeptStacking::compute<Code::SubtractStack>;
                table[codeOf(Code::MultiplyFloat)] = &KeptStacking::compute<Code::MultiplyStack>;
                table[codeOf(Code::DivideFloat)] = &KeptStacking::compute<Code::DivideStack>;
                table[codeOf(Code::SquareRootFloat)] = &KeptStacking::compute<Code::SquareRootStack>;
                table[codeOf(Code::NegateFloat)] = &KeptStacking::compute<Code::NegateStack>;
                table[codeOf(Code::AbsoluteFloat)] = &KeptStacking::compute<Code::AbsoluteStack>;
                table[codeOf(Code::RoundFloat)] = &KeptStacking::compute<Code::RoundStack>;
                table[codeOf(Code::ConvertIntegerToFloat)] = &KeptStacking::convertInteger;
                table[codeOf(Code::TruncateFloat)] = &KeptStacking::truncate;
                table[codeOf(Code::CompareFloats)] = &KeptStacking::compare;
                table[codeOf(Code::LoadFloat)] = &KeptStacking::load;
                table[codeOf(Code::StoreFloat)] = &KeptStacking::store;
                table[codeOf(Code::WidenToFloat)] = &KeptStacking::widen;
                table[codeOf(Code::NarrowFloat)] = &KeptStacking::narrow;
                table[codeOf(Code::FloatOfBits)] = &KeptStacking::ofBits;
                return table;
            }

            Block& m_Block;
            Builder m_Out;
            std::uint32_t& m_Slots;
            // For each slot the block had, the number of the last instruction that reads
            // it and one more: zero where none does.
            std::vector<std::uint32_t> m_Read;
            // The slot each register of the stack holds the value of, the top last.
            std::vector<std::uint32_t> m_Stack;
            // The instruction being made the stack's, by its number in the block as it
            // was.
            std::uint32_t m_Index = 0;
            std::uint32_t m_Scratch = NoSlot;
        };

        void KeptStacking::run()
        {
            static constexpr std::array<Expansion, CodeCount> ExpansionTable = makeExpansionTable();
            std::vector<Instruction> instructions = std::exchange(m_Block.Instructions, {});
            for (std::uint32_t index = 0; index < instructions.size(); index++)
            {
                const Instruction& instruction = instructions[index];
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (isSlot(operand) && reads(operand.Access) && operand.Slot < m_Read.size())
                    {
                        m_Read[operand.Slot] = index + 1;
                    }
                }
            }
            m_Block.Instructions.reserve(instructions.size());
            for (m_Index = 0; m_Index < instructions.size(); m_Index++)
            {
                const Instruction& instruction = instructions[m_Index];
                const Expansion expansion = instruction.Kind == InstructionKind::Host && instruction.Code < CodeCount ? ExpansionTable[instruction.Code] : nullptr;
                // One of x87 values whose operands are not where Placement leaves them
                // stays too, for the verifier to name.
                if (expansion == nullptr || !(this->*expansion)(instruction))
                {
                    keep(instruction, expansion != nullptr);
                }
                sweep(instruction.Operation);
            }
        }
    }

    bool keepOnStack(Block& block, std::uint32_t& slots)
    {
        if (!goesForward(block))
        {
            return false;
        }
        KeptStacking(block, slots).run();
        return true;
    }
}
