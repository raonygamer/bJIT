#include "lower/amd64/Stacking.hpp"

#include "execute/ThreadContext.hpp"
#include "lower/Builder.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"
#include "lower/amd64/StackKeeping.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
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
        // Of the stack's instructions that name no operand.
        constexpr std::uint8_t NoWidth = 0;
        // Of Stacking's own slot: none yet.
        constexpr std::uint32_t NoSlot = UINT32_MAX;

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

        // Makes the stack's instructions of one block's instructions of x87 values.
        class PlainStacking
        {
        public:
            PlainStacking(Block& block, std::uint32_t& slots) :
                m_Block(block),
                m_Out(block),
                m_Slots(slots)
            {
            }

            void run();

            // Whether the instruction is one of x87 values, which both ways of stacking
            // expand: the same codes as KeptStacking's.
            static bool expands(const Instruction& instruction);

        private:
            void push(std::uint32_t slot, std::uint32_t operation)
            {
                m_Out.host(codeOf(Code::PushFloat), FloatWidth, { slotOperand(slot, Access::Read) }, operation);
            }

            void pop(std::uint32_t slot, std::uint32_t operation)
            {
                m_Out.host(codeOf(Code::PopFloat), FloatWidth, { slotOperand(slot, Access::Write) }, operation);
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

            // The values read pushed in the operands' order, so that the last is at the
            // top, the stack's instruction that leaves what it computes of them there,
            // and that popped into the value written.
            template <Code Computed>
            bool compute(const Instruction& instruction)
            {
                if (!std::all_of(instruction.Operands.begin(), instruction.Operands.begin() + instruction.OperandCount, isSlot))
                {
                    return false;
                }
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    if (reads(instruction.Operands[i].Access))
                    {
                        push(instruction.Operands[i].Slot, instruction.Operation);
                    }
                }
                m_Out.host(codeOf(Computed), NoWidth, {}, instruction.Operation);
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    if (writes(instruction.Operands[i].Access))
                    {
                        pop(instruction.Operands[i].Slot, instruction.Operation);
                    }
                }
                return true;
            }

            // Operand 1 below operand 0, which is compared against it and popped; then
            // operand 1 popped, by an instruction that leaves the flags.
            bool compare(const Instruction& instruction)
            {
                if (!isSlot(instruction.Operands[0]) || !isSlot(instruction.Operands[1]))
                {
                    return false;
                }
                push(instruction.Operands[1].Slot, instruction.Operation);
                push(instruction.Operands[0].Slot, instruction.Operation);
                if (instruction.FlagsWritten != NoRegister)
                {
                    m_Out.leaving(instruction.FlagsWritten, codeOf(Code::CompareStack), NoWidth, {}, instruction.Operation);
                }
                else
                {
                    m_Out.host(codeOf(Code::CompareStack), NoWidth, {}, instruction.Operation);
                }
                m_Out.host(codeOf(Code::DropStack), NoWidth, {}, instruction.Operation);
                return true;
            }

            // The integer stored to the slot of the value it becomes, pushed from there,
            // and popped into the slot as that value.
            bool convertInteger(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || !isGeneral(from))
                {
                    return false;
                }
                m_Out.host(codeOf(Code::Mov), instruction.Width, { slotOperand(to.Slot, Access::Write), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                m_Out.host(codeOf(Code::PushInteger), instruction.Width, { slotOperand(to.Slot, Access::Read) }, instruction.Operation);
                pop(to.Slot, instruction.Operation);
                return true;
            }

            // The value pushed, popped truncated into Stacking's slot, and the register
            // loaded from there.
            bool truncate(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isGeneral(to) || !isSlot(from))
                {
                    return false;
                }
                const std::uint32_t held = scratch();
                push(from.Slot, instruction.Operation);
                m_Out.host(codeOf(Code::PopTruncated), instruction.Width, { slotOperand(held, Access::Write) }, instruction.Operation);
                m_Out.host(codeOf(Code::Mov), instruction.Width, { hostOperand(to.Host, Access::Write), slotOperand(held, Access::Read) }, instruction.Operation);
                return true;
            }

            // The memory's f80 pushed, and popped into the value's slot.
            bool load(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || from.Kind != OperandKind::Memory)
                {
                    return false;
                }
                m_Out.host(codeOf(Code::PushFloat), FloatWidth, { memoryOperand(from.Memory, Access::Read) }, instruction.Operation, instruction.Landing);
                pop(to.Slot, instruction.Operation);
                return true;
            }

            // The value pushed from its slot, and popped into the memory.
            bool store(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (to.Kind != OperandKind::Memory || !isSlot(from))
                {
                    return false;
                }
                push(from.Slot, instruction.Operation);
                m_Out.host(codeOf(Code::PopFloat), FloatWidth, { memoryOperand(to.Memory, Access::Write) }, instruction.Operation, instruction.Landing);
                return true;
            }

            // The f32 or f64 stored to the slot of the value it becomes, pushed from
            // there, and popped into the slot as that value.
            bool widen(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || !isVector(from))
                {
                    return false;
                }
                m_Out.host(codeOf(instruction.Width == SingleWidth ? Code::StoreSingle : Code::StoreDouble), instruction.Width, { slotOperand(to.Slot, Access::Write), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                m_Out.host(codeOf(Code::PushFloat), instruction.Width, { slotOperand(to.Slot, Access::Read) }, instruction.Operation);
                pop(to.Slot, instruction.Operation);
                return true;
            }

            // The value pushed, popped as an f32 or an f64 into Stacking's slot, and the
            // register loaded from there.
            bool narrow(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isVector(to) || !isSlot(from))
                {
                    return false;
                }
                const std::uint32_t held = scratch();
                push(from.Slot, instruction.Operation);
                m_Out.host(codeOf(Code::PopFloat), instruction.Width, { slotOperand(held, Access::Write) }, instruction.Operation);
                m_Out.host(codeOf(instruction.Width == SingleWidth ? Code::LoadSingle : Code::LoadDouble), instruction.Width, { hostOperand(to.Host, Access::Write), slotOperand(held, Access::Read) }, instruction.Operation);
                return true;
            }

            // The register stored whole to the value's slot, whose first 10 bytes are the
            // value then: nothing of the stack's.
            bool ofBits(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isSlot(to) || !isVector(from))
                {
                    return false;
                }
                m_Out.host(codeOf(Code::StoreVector), instruction.Width, { slotOperand(to.Slot, Access::Write), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                return true;
            }

            using Expansion = bool (PlainStacking::*)(const Instruction&);

            // What each instruction of x87 values becomes, by its code: none for every
            // other instruction.
            static constexpr std::array<Expansion, CodeCount> makeExpansionTable() noexcept
            {
                std::array<Expansion, CodeCount> table{};
                table[codeOf(Code::AddFloat)] = &PlainStacking::compute<Code::AddStack>;
                table[codeOf(Code::SubtractFloat)] = &PlainStacking::compute<Code::SubtractStack>;
                table[codeOf(Code::MultiplyFloat)] = &PlainStacking::compute<Code::MultiplyStack>;
                table[codeOf(Code::DivideFloat)] = &PlainStacking::compute<Code::DivideStack>;
                table[codeOf(Code::SquareRootFloat)] = &PlainStacking::compute<Code::SquareRootStack>;
                table[codeOf(Code::NegateFloat)] = &PlainStacking::compute<Code::NegateStack>;
                table[codeOf(Code::AbsoluteFloat)] = &PlainStacking::compute<Code::AbsoluteStack>;
                table[codeOf(Code::RoundFloat)] = &PlainStacking::compute<Code::RoundStack>;
                table[codeOf(Code::ConvertIntegerToFloat)] = &PlainStacking::convertInteger;
                table[codeOf(Code::TruncateFloat)] = &PlainStacking::truncate;
                table[codeOf(Code::CompareFloats)] = &PlainStacking::compare;
                table[codeOf(Code::LoadFloat)] = &PlainStacking::load;
                table[codeOf(Code::StoreFloat)] = &PlainStacking::store;
                table[codeOf(Code::WidenToFloat)] = &PlainStacking::widen;
                table[codeOf(Code::NarrowFloat)] = &PlainStacking::narrow;
                table[codeOf(Code::FloatOfBits)] = &PlainStacking::ofBits;
                return table;
            }

            Block& m_Block;
            Builder m_Out;
            std::uint32_t& m_Slots;
            std::uint32_t m_Scratch = NoSlot;
        };

        bool PlainStacking::expands(const Instruction& instruction)
        {
            static constexpr std::array<Expansion, CodeCount> ExpansionTable = makeExpansionTable();
            return instruction.Kind == InstructionKind::Host && instruction.Code < CodeCount && ExpansionTable[instruction.Code] != nullptr;
        }

        void PlainStacking::run()
        {
            static constexpr std::array<Expansion, CodeCount> ExpansionTable = makeExpansionTable();
            std::vector<Instruction> instructions = std::exchange(m_Block.Instructions, {});
            m_Block.Instructions.reserve(instructions.size());
            for (const Instruction& instruction : instructions)
            {
                const Expansion expansion = instruction.Kind == InstructionKind::Host && instruction.Code < CodeCount ? ExpansionTable[instruction.Code] : nullptr;
                // One that is not of x87 values stays, and so does one whose operands
                // are not where Placement leaves them, for the verifier to name.
                if (expansion == nullptr || !(this->*expansion)(instruction))
                {
                    m_Block.Instructions.push_back(instruction);
                }
            }
        }

        // How a vector register's bits that the stack exchanges go through a slot: of
        // the instruction's width, the store and the load of those bits, and the bits
        // they are of. An f80's are its register's whole, and nothing loads them.
        struct SlotExchange
        {
            std::uint8_t Width = 0;
            Code Store = Code::Count;
            Code Load = Code::Count;
            std::uint8_t Moved = 0;
        };

        constexpr std::uint8_t DoubleWidth = 64;
        constexpr std::uint8_t VectorWidth = 128;

        constexpr std::array<SlotExchange, 3> SlotExchangeTable = { {
            { SingleWidth, Code::StoreSingle, Code::LoadSingle, SingleWidth },
            { DoubleWidth, Code::StoreDouble, Code::LoadDouble, DoubleWidth },
            { FloatWidth, Code::StoreVector, Code::Count, VectorWidth },
        } };

        // Has the instructions of the guest's entries that exchange a register with
        // the stack exchange a slot with it, which the register is stored to before or
        // loaded from after: the stack exchanges with memory only. One that reads
        // memory already stays; one that writes a register has no encoding, and stays
        // only where its register is none, for the verifier to name. With
        // exchangedInContext, the context's Exchange is that slot, which needs no frame.
        class EntryExchange
        {
        public:
            EntryExchange(Block& block, std::uint32_t& slots, bool exchangedInContext) :
                m_Block(block),
                m_Out(block),
                m_Slots(slots),
                m_InContext(exchangedInContext)
            {
            }

            void run();

        private:
            // The cell the exchanges go through, as memory of width bits: the context's
            // Exchange, or the block's last slot from the first one.
            Operand held(Access access, std::uint8_t width)
            {
                if (m_InContext)
                {
                    return memoryOperand(hostMemory(Context, static_cast<std::int32_t>(offsetof(ThreadContext, Exchange)), static_cast<std::uint8_t>(width / 8)), access);
                }
                if (m_Held == NoSlot)
                {
                    m_Held = m_Slots++;
                }
                return slotOperand(m_Held, access);
            }

            static const SlotExchange* exchangeOf(std::uint8_t width)
            {
                const auto found = std::ranges::find(SlotExchangeTable, width, &SlotExchange::Width);
                return found != SlotExchangeTable.end() ? &*found : nullptr;
            }

            // A register the instruction reads, stored to the slot first; and one it
            // writes, loaded from the slot after.
            bool readFloat(const Instruction& instruction)
            {
                const Operand& from = instruction.Operands[1];
                const SlotExchange* const exchange = exchangeOf(instruction.Width);
                if (!isVector(from) || exchange == nullptr)
                {
                    return false;
                }
                m_Out.host(codeOf(exchange->Store), exchange->Moved, { held(Access::Write, exchange->Moved), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                m_Out.host(instruction.Code, instruction.Width, { instruction.Operands[0], held(Access::Read, instruction.Width) }, instruction.Operation);
                return true;
            }

            bool readInteger(const Instruction& instruction)
            {
                const Operand& from = instruction.Operands[1];
                if (!isGeneral(from))
                {
                    return false;
                }
                m_Out.host(codeOf(Code::Mov), instruction.Width, { held(Access::Write, instruction.Width), hostOperand(from.Host, Access::Read) }, instruction.Operation);
                m_Out.host(instruction.Code, instruction.Width, { instruction.Operands[0], held(Access::Read, instruction.Width) }, instruction.Operation);
                return true;
            }

            // A register the instruction writes is Written's memory, the slot, then
            // loaded from there by a load that writes all of it: a vector register's
            // rest zero, a general one's bits above the instruction's, by movzx of 16
            // bits and a mov of 32, which zeroes the upper half, or of 64.
            template <Code Written>
            bool writeFloat(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[1];
                const SlotExchange* const exchange = exchangeOf(instruction.Width);
                if (!isVector(to) || exchange == nullptr || exchange->Load == Code::Count)
                {
                    return false;
                }
                m_Out.host(codeOf(Written), instruction.Width, { instruction.Operands[0], held(Access::Write, instruction.Width) }, instruction.Operation);
                m_Out.host(codeOf(exchange->Load), exchange->Moved, { hostOperand(to.Host, Access::Write), held(Access::Read, exchange->Moved) }, instruction.Operation);
                return true;
            }

            template <Code Written>
            bool writeInteger(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[1];
                if (!isGeneral(to))
                {
                    return false;
                }
                constexpr std::uint8_t WordWidth = 32;
                const Code load = instruction.Width < WordWidth ? Code::MovZeroExtend : Code::Mov;
                m_Out.host(codeOf(Written), instruction.Width, { instruction.Operands[0], held(Access::Write, instruction.Width) }, instruction.Operation);
                m_Out.host(codeOf(load), instruction.Width, { hostOperand(to.Host, Access::Write), held(Access::Read, instruction.Width) }, instruction.Operation);
                return true;
            }

            using Expansion = bool (EntryExchange::*)(const Instruction&);

            static constexpr std::array<Expansion, CodeCount> makeExpansionTable() noexcept
            {
                std::array<Expansion, CodeCount> table{};
                table[codeOf(Code::PushEntryFloat)] = &EntryExchange::readFloat;
                table[codeOf(Code::PushEntryInteger)] = &EntryExchange::readInteger;
                table[codeOf(Code::StoreEntryFloat)] = &EntryExchange::writeFloat<Code::StoreEntryFloatToMemory>;
                table[codeOf(Code::StoreEntryStatus)] = &EntryExchange::writeInteger<Code::StoreEntryStatusToMemory>;
                table[codeOf(Code::StoreEntryInteger)] = &EntryExchange::writeInteger<Code::StoreEntryIntegerToMemory>;
                table[codeOf(Code::StoreEntryIntegerPopped)] = &EntryExchange::writeInteger<Code::StoreEntryIntegerPoppedToMemory>;
                table[codeOf(Code::StoreEntryTruncatedPopped)] = &EntryExchange::writeInteger<Code::StoreEntryTruncatedPoppedToMemory>;
                for (std::size_t code = codeOf(Code::AddEntryOfFloat); code <= codeOf(Code::DivideEntryOfFloatReversed); code++)
                {
                    table[code] = &EntryExchange::readFloat;
                }
                for (std::size_t code = codeOf(Code::AddEntryOfInteger); code <= codeOf(Code::DivideEntryOfIntegerReversed); code++)
                {
                    table[code] = &EntryExchange::readInteger;
                }
                table[codeOf(Code::CompareEntryOfFloat)] = &EntryExchange::readFloat;
                table[codeOf(Code::CompareEntryOfInteger)] = &EntryExchange::readInteger;
                return table;
            }

            Block& m_Block;
            Builder m_Out;
            std::uint32_t& m_Slots;
            std::uint32_t m_Held = NoSlot;
            bool m_InContext;
        };

        void EntryExchange::run()
        {
            static constexpr std::array<Expansion, CodeCount> ExpansionTable = makeExpansionTable();
            const auto exchanges = [](const Instruction& instruction)
            {
                return instruction.Kind == InstructionKind::Host && instruction.Code < CodeCount && ExpansionTable[instruction.Code] != nullptr;
            };
            if (std::ranges::none_of(m_Block.Instructions, exchanges))
            {
                return;
            }
            std::vector<Instruction> instructions = std::exchange(m_Block.Instructions, {});
            m_Block.Instructions.reserve(instructions.size());
            for (const Instruction& instruction : instructions)
            {
                if (!exchanges(instruction) || !(this->*ExpansionTable[instruction.Code])(instruction))
                {
                    m_Block.Instructions.push_back(instruction);
                }
            }
        }
    }

    void stack(Block& block, std::uint32_t& slots, bool kept, bool exchangedInContext)
    {
        EntryExchange(block, slots, exchangedInContext).run();
        // A block of no x87 values has nothing to stack, and the stack empty throughout.
        if (std::ranges::none_of(block.Instructions, &PlainStacking::expands))
        {
            return;
        }
        if (kept && keepOnStack(block, slots))
        {
            return;
        }
        PlainStacking(block, slots).run();
    }
}
