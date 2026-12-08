#include "lower/amd64/BlockSelector.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/TitleLayout.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;
        using bil::FlagIdiom;
        using bil::FlagMatch;
        using bil::Op;
        using bil::Opcode;
        using bil::Type;
        using Kind = MachineInstruction::Kind;
        namespace slots = lift::slots;

        constexpr std::uint32_t Nothing = 0xFFFFFFFF;
        // A slot's value where the region began, which a copy took from its home.
        constexpr std::uint32_t AtEntry = 0xFFFFFFFE;
        constexpr std::uint32_t RegisterCount = 8;

        // The host register each title register is kept in, by slot.
        constexpr std::uint8_t HomeTable[RegisterCount] = { 0, 1, 2, 3, 9, 5, 6, 7 };

        constexpr RegisterMask AllHomes = 0b1110'1111u | (1u << 9);

        // The status flags, as selection tracks them, and their slots.
        constexpr std::uint32_t FlagCount = 6;
        constexpr std::uint32_t FlagSlotTable[FlagCount] = { slots::CF, slots::PF, slots::AF, slots::ZF, slots::SF, slots::OF };

        enum : std::uint32_t
        {
            Carry,
            Parity,
            Adjust,
            Zero,
            Sign,
            Overflow
        };

        constexpr std::uint8_t AllFlags = 0x3F;

        constexpr std::uint8_t bitOf(std::uint32_t flag)
        {
            return static_cast<std::uint8_t>(1u << flag);
        }

        // The condition code that holds where a flag is set, or none for AF.
        constexpr std::optional<x86::CondCode> FlagConditionTable[FlagCount] = { x86::CondCode::kC, x86::CondCode::kP, std::nullopt, x86::CondCode::kZ, x86::CondCode::kS, x86::CondCode::kO };

        std::optional<std::uint32_t> flagOfSlot(std::uint32_t slot)
        {
            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
            {
                if (FlagSlotTable[flag] == slot)
                {
                    return flag;
                }
            }
            return std::nullopt;
        }

        bool isRegisterSlot(std::uint32_t slot)
        {
            return slot < RegisterCount;
        }

        // The ops the block selector has patterns for, as the lifter writes them.
        constexpr Opcode SelectableTable[] = {
            Opcode::Const,
            Opcode::GetState,
            Opcode::SetState,
            Opcode::Extract,
            Opcode::Insert,
            Opcode::Add,
            Opcode::Sub,
            Opcode::And,
            Opcode::Or,
            Opcode::Xor,
            Opcode::Neg,
            Opcode::Not,
            Opcode::PopCount,
            Opcode::ZeroExtend,
            Opcode::SignExtend,
            Opcode::Truncate,
            Opcode::Equal,
            Opcode::NotEqual,
            Opcode::Select,
            Opcode::AddCarry,
            Opcode::AddOverflow,
            Opcode::SubBorrow,
            Opcode::SubOverflow,
            Opcode::Load,
            Opcode::Store,
            Opcode::Barrier,
            Opcode::Jump,
            Opcode::Branch,
            Opcode::Exit,
            Opcode::Indirect,
            Opcode::Call,
            Opcode::CallIndirect,
            Opcode::Return,
            Opcode::Stop,
        };

        // The forms of host instruction that set the flags of a title instruction.
        enum class Form : std::uint8_t
        {
            None,
            Add,
            Sub,
            AddCarry,
            SubBorrow,
            Increment,
            Decrement,
            And,
            Or,
            Xor,
            Negate
        };

        struct FormInfo
        {
            InstId Id;
            // The flags it sets, and those it leaves undefined.
            std::uint8_t Defined;
            std::uint8_t Undefined;
        };

        constexpr FormInfo FormTable[] = {
            { x86::Inst::kIdNone, 0, 0 },
            { x86::Inst::kIdAdd, AllFlags, 0 },
            { x86::Inst::kIdSub, AllFlags, 0 },
            { x86::Inst::kIdAdc, AllFlags, 0 },
            { x86::Inst::kIdSbb, AllFlags, 0 },
            { x86::Inst::kIdInc, AllFlags & ~bitOf(Carry), 0 },
            { x86::Inst::kIdDec, AllFlags & ~bitOf(Carry), 0 },
            { x86::Inst::kIdAnd, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdOr, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdXor, AllFlags & ~bitOf(Adjust), bitOf(Adjust) },
            { x86::Inst::kIdNeg, AllFlags, 0 },
        };

        const FormInfo& infoOf(Form form)
        {
            return FormTable[static_cast<std::size_t>(form)];
        }

        // The flags of one title instruction: the host instruction that sets them, what it
        // computes from, and the values the lifter wrote them with.
        struct Group
        {
            Form Kind = Form::None;
            std::uint32_t Left = Nothing;
            std::uint32_t Right = Nothing;
            std::uint32_t CarryIn = Nothing;
            std::uint32_t Result = Nothing;
            std::array<std::uint32_t, FlagCount> Written{ Nothing, Nothing, Nothing, Nothing, Nothing, Nothing };
            std::uint8_t Mask = 0;
            bool Emitted = false;
        };

        // What RFLAGS holds for one flag.
        struct Held
        {
            enum class Kind : std::uint8_t
            {
                // Its value where the region began.
                Entry,
                // Value Op, which the selected code of Instruction set.
                Value,
                // What Instruction's host code left there, which the title's leaves
                // undefined: any value the lifter wrote for that instruction, or Op, the
                // value the slot had, where the lifter left it as it was.
                Undefined,
                // What Instruction's host code left there, which nothing may read.
                Garbage
            };

            Kind What = Kind::Entry;
            std::uint32_t Op = Nothing;
            std::uint32_t Instruction = Nothing;
        };

        constexpr std::int64_t PageSize = std::int64_t{ 1 } << TitleWrites::PageShift;

        // Marks of stores not made yet: the pages of [base + index << shift + First, that
        // + End - First).
        struct PendingMarks
        {
            std::uint32_t Base = 0;
            std::uint32_t Index = 0;
            std::uint32_t Shift = 0;
            std::int64_t First = 0;
            std::int64_t End = 0;
        };

        // Sums of up to two values' registers, one shifted, and a displacement.
        struct AddressForm
        {
            std::uint32_t Base = Nothing;
            std::uint32_t Index = Nothing;
            std::uint32_t Shift = 0;
            std::uint32_t Displacement = 0;
            bool Stack = false;
        };

        x86::Gp gpOf(std::uint32_t reg, std::uint32_t width)
        {
            const std::uint32_t id = Operand_::virt_index_to_virt_id(reg);
            switch (width)
            {
            case 8:
                return x86::Gp::make_r8(id);
            case 16:
                return x86::Gp::make_r16(id);
            case 64:
                return x86::Gp::make_r64(id);
            default:
                return x86::Gp::make_r32(id);
            }
        }

        std::uint32_t widthOf(Type type)
        {
            const std::uint32_t width = bil::bitWidth(type);
            return width < 8 ? 8 : width;
        }

        class BlockSelector
        {
        public:
            BlockSelector(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, bool bmi2, MachineBlock& code) :
                m_Block(block),
                m_Ops(block.Ops),
                m_Instructions(instructions),
                m_Based(based),
                m_BMI2(bmi2),
                m_Code(code)
            {
            }

            std::optional<std::uint32_t> select()
            {
                m_Code.clear();
                m_PendingMarks.clear();
                m_Code.Homes = AllHomes;
                prepare();
                restart();
                for (m_At = 0; m_At < m_Ops.size(); m_At++)
                {
                    const Op& op = m_Ops[m_At];
                    if (op.Source != m_Source || m_At == 0)
                    {
                        if (!enter(op.Source))
                        {
                            return m_Failed;
                        }
                    }
                    if (m_Instructions[m_Instruction].Native)
                    {
                        if (bil::info(op.Code).Terminator)
                        {
                            return std::nullopt;
                        }
                        continue;
                    }
                    if (!statement(op))
                    {
                        return m_Failed;
                    }
                    if (bil::info(op.Code).Terminator)
                    {
                        return std::nullopt;
                    }
                }
                return fail(m_Instruction);
            }

        private:
            // Analysis.

            void prepare()
            {
                const std::size_t count = m_Ops.size();
                m_Value.assign(count, Nothing);
                m_Covered.assign(count, false);
                m_Needed.assign(count, false);
                m_Foldable.assign(count, false);
                m_FinalSlot.assign(count, Nothing);
                m_Groups.clear();
                m_GroupAt.assign(count, Nothing);
                m_InsertedInto.assign(count, Nothing);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    const Op& op = m_Ops[i];
                    if (op.Code == Opcode::Insert && op.Immediate == 0 && (op.Auxiliary == 8 || op.Auxiliary == 16) && op.DataType == Type::I32)
                    {
                        m_InsertedInto[op.Operands[1]] = i;
                    }
                }
                // The flags each instruction writes, and the ops that compute them, which
                // RFLAGS holds rather than registers.
                for (std::uint32_t first = 0; first < count;)
                {
                    std::uint32_t end = first;
                    while (end < count && m_Ops[end].Source == m_Ops[first].Source)
                    {
                        end++;
                    }
                    Group group;
                    for (std::uint32_t i = first; i < end; i++)
                    {
                        const Op& op = m_Ops[i];
                        const auto slot = static_cast<std::uint32_t>(op.Immediate);
                        if (op.Code == Opcode::SetState)
                        {
                            if (const std::optional<std::uint32_t> flag = flagOfSlot(slot))
                            {
                                group.Written[*flag] = op.Operands[0];
                                group.Mask |= bitOf(*flag);
                            }
                        }
                    }
                    if (group.Mask != 0)
                    {
                        if (classify(group))
                        {
                            for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                            {
                                if (group.Written[flag] != Nothing)
                                {
                                    cover(group.Written[flag], first);
                                }
                            }
                        }
                        else
                        {
                            group.Kind = Form::None;
                        }
                        const auto index = static_cast<std::uint32_t>(m_Groups.size());
                        m_Groups.push_back(group);
                        for (std::uint32_t i = first; i < end; i++)
                        {
                            m_GroupAt[i] = index;
                        }
                    }
                    first = end;
                }
                // What is needed in registers: values that statements use, but not the
                // flags RFLAGS holds or the conditions computed from them.
                for (std::uint32_t i = static_cast<std::uint32_t>(count); i-- > 0;)
                {
                    const Op& op = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(op.Immediate);
                    bool needs = m_Needed[i];
                    if (op.Code == Opcode::SetState && isRegisterSlot(slot))
                    {
                        needs = true;
                        if (m_FinalSlot[op.Operands[0]] == Nothing)
                        {
                            m_FinalSlot[op.Operands[0]] = slot;
                        }
                    }
                    else if (op.Code == Opcode::Store || op.Code == Opcode::Indirect || op.Code == Opcode::CallIndirect || op.Code == Opcode::Return)
                    {
                        needs = true;
                    }
                    if (!needs || m_Covered[i])
                    {
                        continue;
                    }
                    m_Needed[i] = true;
                    const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
                    for (std::uint32_t operand = 0; operand < operandCount; operand++)
                    {
                        // A select's condition is a condition code.
                        if (op.Code == Opcode::Select && operand == 0)
                        {
                            continue;
                        }
                        m_Needed[op.Operands[operand]] = true;
                    }
                }
                // A load used once, by an op of its own instruction with no access between,
                // is that op's memory operand.
                for (std::uint32_t i = 0; i < count; i++)
                {
                    if (m_Ops[i].Code != Opcode::Load)
                    {
                        continue;
                    }
                    std::uint32_t users = 0;
                    std::uint32_t user = Nothing;
                    for (std::uint32_t j = i + 1; j < count; j++)
                    {
                        const Op& op = m_Ops[j];
                        const std::uint32_t operandCount = bil::info(op.Code).OperandCount;
                        for (std::uint32_t operand = 0; operand < operandCount; operand++)
                        {
                            if (op.Operands[operand] == i && !m_Covered[j])
                            {
                                users++;
                                user = j;
                            }
                        }
                    }
                    if (users != 1 || m_Ops[user].Source != m_Ops[i].Source)
                    {
                        continue;
                    }
                    bool accessed = false;
                    for (std::uint32_t j = i + 1; j < user; j++)
                    {
                        const Opcode code = m_Ops[j].Code;
                        accessed = accessed || code == Opcode::Store || code == Opcode::AtomicRMW || code == Opcode::CmpXchg || code == Opcode::Barrier || code == Opcode::Fence;
                    }
                    m_Foldable[i] = !accessed;
                }
            }

            // Marks flag value and the ops computing it, which the host instruction of its
            // group replaces.
            void cover(std::uint32_t value, std::uint32_t first)
            {
                if (value < first || m_Ops[value].Code == Opcode::Const || m_Covered[value])
                {
                    return;
                }
                const Op& op = m_Ops[value];
                const bool flagShaped = op.DataType == Type::I1 || op.Code == Opcode::PopCount || op.Code == Opcode::Xor || op.Code == Opcode::Truncate;
                if (!flagShaped || op.Code == Opcode::GetState)
                {
                    return;
                }
                m_Covered[value] = true;
                const FlagMatch match = bil::matchFlag(m_Block, value);
                if (match.Idiom == FlagIdiom::Adjust)
                {
                    // extract(xor(xor(left, right), root), 4, 1).
                    const std::uint32_t outer = op.Operands[0];
                    m_Covered[outer] = true;
                    m_Covered[m_Ops[outer].Operands[0]] = true;
                }
                else if (match.Idiom == FlagIdiom::Parity)
                {
                    // not(trunc(popcount(trunc(root, 8)), 1)).
                    std::uint32_t inner = op.Operands[0];
                    while (inner >= first && (m_Ops[inner].Code == Opcode::Truncate || m_Ops[inner].Code == Opcode::PopCount) && m_Ops[inner].DataType != Type::I32)
                    {
                        m_Covered[inner] = true;
                        inner = m_Ops[inner].Operands[0];
                    }
                }
            }

            const Op& opOf(std::uint32_t value) const
            {
                return m_Ops[value];
            }

            bool isConstant(std::uint32_t value, std::uint64_t constant) const
            {
                return bil::isConstant(m_Block, value, constant);
            }

            bool isNoCarry(std::uint32_t carry, std::uint32_t expected) const
            {
                return expected == Nothing ? isConstant(carry, 0) : carry == expected;
            }

            // The host instruction a title instruction's flags come from, by what the lifter
            // wrote them with: Lifter::arithmetic's, increment's and negate's shapes.
            bool classify(Group& group) const
            {
                const auto matchOf = [&](std::uint32_t flag)
                {
                    return group.Written[flag] == Nothing ? FlagMatch{} : bil::matchFlag(m_Block, group.Written[flag]);
                };
                // The result, from ZF, SF, PF or AF.
                std::uint32_t root = Nothing;
                for (const std::uint32_t flag : { Zero, Sign, Parity, Adjust })
                {
                    const FlagMatch match = matchOf(flag);
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    std::uint32_t found = Nothing;
                    if (match.Idiom == FlagIdiom::Zero || match.Idiom == FlagIdiom::Bit || match.Idiom == FlagIdiom::Adjust)
                    {
                        found = match.Root;
                    }
                    else if (match.Idiom == FlagIdiom::Parity)
                    {
                        found = match.Root;
                    }
                    if (found == Nothing)
                    {
                        return false;
                    }
                    if (root == Nothing)
                    {
                        root = found;
                    }
                }
                const FlagMatch carry = matchOf(Carry);
                const FlagMatch overflow = matchOf(Overflow);
                if (root != Nothing)
                {
                    const Op& op = opOf(root);
                    group.Result = root;
                    if (op.Code == Opcode::Add || op.Code == Opcode::Sub)
                    {
                        group.Left = op.Operands[0];
                        group.Right = op.Operands[1];
                        // ADC and SBB: (left op right) op zext(CF).
                        const Op& outer = opOf(op.Operands[1]);
                        if (outer.Code == Opcode::ZeroExtend && opOf(outer.Operands[0]).DataType == Type::I1 && opOf(op.Operands[0]).Code == op.Code)
                        {
                            group.CarryIn = outer.Operands[0];
                            group.Left = opOf(op.Operands[0]).Operands[0];
                            group.Right = opOf(op.Operands[0]).Operands[1];
                        }
                        const bool adds = op.Code == Opcode::Add;
                        if (group.CarryIn != Nothing)
                        {
                            group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                        }
                        else if (group.Written[Carry] == Nothing && isConstant(group.Right, 1))
                        {
                            group.Kind = adds ? Form::Increment : Form::Decrement;
                        }
                        else
                        {
                            group.Kind = adds ? Form::Add : Form::Sub;
                        }
                    }
                    else if (op.Code == Opcode::And || op.Code == Opcode::Or || op.Code == Opcode::Xor)
                    {
                        group.Left = op.Operands[0];
                        group.Right = op.Operands[1];
                        constexpr std::pair<Opcode, Form> LogicTable[] = { { Opcode::And, Form::And }, { Opcode::Or, Form::Or }, { Opcode::Xor, Form::Xor } };
                        for (const auto& [code, form] : LogicTable)
                        {
                            if (code == op.Code)
                            {
                                group.Kind = form;
                            }
                        }
                    }
                    else if (op.Code == Opcode::Neg)
                    {
                        group.Left = op.Operands[0];
                        group.Kind = Form::Negate;
                    }
                    else
                    {
                        return false;
                    }
                }
                else if (carry.Idiom == FlagIdiom::Carry || overflow.Idiom == FlagIdiom::Overflow)
                {
                    // CMP and SUB whose result nothing reads: CF and OF alone.
                    const FlagMatch& match = carry.Idiom == FlagIdiom::Carry ? carry : overflow;
                    const bool adds = match.Code == Opcode::AddCarry || match.Code == Opcode::AddOverflow;
                    group.Left = match.Left;
                    group.Right = match.Right;
                    if (!isConstant(match.Carry, 0))
                    {
                        group.CarryIn = match.Carry;
                        group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                    }
                    else
                    {
                        group.Kind = adds ? Form::Add : Form::Sub;
                    }
                }
                else
                {
                    return false;
                }
                if (!isWidth(group.Left))
                {
                    return false;
                }
                const bool adds = group.Kind == Form::Add || group.Kind == Form::AddCarry || group.Kind == Form::Increment;
                const bool subtracts = group.Kind == Form::Sub || group.Kind == Form::SubBorrow || group.Kind == Form::Decrement;
                const Opcode carryCode = adds ? Opcode::AddCarry : Opcode::SubBorrow;
                const Opcode overflowCode = adds ? Opcode::AddOverflow : Opcode::SubOverflow;
                const std::uint32_t width = widthOf(opOf(group.Left).DataType);
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if (group.Written[flag] == Nothing)
                    {
                        continue;
                    }
                    const FlagMatch match = matchOf(flag);
                    bool matches = false;
                    switch (flag)
                    {
                    case Carry:
                        if (adds || subtracts)
                        {
                            matches = match.Idiom == FlagIdiom::Carry && match.Code == carryCode && match.Left == group.Left && match.Right == group.Right && isNoCarry(match.Carry, group.CarryIn);
                        }
                        else if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::NonZero && match.Root == group.Left;
                        }
                        else
                        {
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        break;
                    case Overflow:
                        if (adds || subtracts)
                        {
                            matches = match.Idiom == FlagIdiom::Overflow && match.Code == overflowCode && match.Left == group.Left && match.Right == group.Right && isNoCarry(match.Carry, group.CarryIn);
                        }
                        else if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::Overflow && match.Code == Opcode::SubOverflow && isConstant(match.Left, 0) && match.Right == group.Left && isConstant(match.Carry, 0);
                        }
                        else
                        {
                            matches = match.Idiom == FlagIdiom::Constant && match.Index == 0;
                        }
                        break;
                    case Zero:
                        matches = match.Idiom == FlagIdiom::Zero && match.Root == group.Result;
                        break;
                    case Sign:
                        matches = match.Idiom == FlagIdiom::Bit && match.Root == group.Result && match.Index == width - 1;
                        break;
                    case Parity: {
                        const bool truncated = group.Result != Nothing && opOf(group.Result).Code == Opcode::Truncate && match.Root == opOf(group.Result).Operands[0];
                        matches = match.Idiom == FlagIdiom::Parity && (match.Root == group.Result || truncated);
                        break;
                    }
                    default:
                        if (group.Kind == Form::Negate)
                        {
                            matches = match.Idiom == FlagIdiom::Adjust && isConstant(match.Left, 0) && match.Right == group.Left && match.Root == group.Result;
                        }
                        else
                        {
                            matches = (adds || subtracts) && match.Idiom == FlagIdiom::Adjust && match.Left == group.Left && match.Right == group.Right && match.Root == group.Result;
                        }
                        break;
                    }
                    if (!matches)
                    {
                        return false;
                    }
                }
                return true;
            }

            bool isWidth(std::uint32_t value) const
            {
                const Type type = opOf(value).DataType;
                return type == Type::I8 || type == Type::I16 || type == Type::I32;
            }

            // Code.

            std::optional<std::uint32_t> fail(std::uint32_t instruction)
            {
                m_Failed = instruction;
                return instruction;
            }

            bool failed(std::uint32_t instruction)
            {
                m_Failed = instruction;
                return false;
            }

            std::uint32_t newRegister(RegisterClass registerClass, std::uint8_t hint = 0xFF)
            {
                m_Code.Registers.push_back({ registerClass, hint });
                return static_cast<std::uint32_t>(m_Code.Registers.size() - 1);
            }

            MachineInstruction& add(Kind kind)
            {
                MachineInstruction& instruction = m_Code.Code.emplace_back();
                instruction.What = kind;
                instruction.Source = m_Source;
                instruction.Instruction = m_Instruction;
                return instruction;
            }

            void inst(InstId id, std::initializer_list<Operand> operands)
            {
                MachineInstruction& instruction = add(Kind::Instruction);
                instruction.Id = id;
                for (const Operand& operand : operands)
                {
                    instruction.Operands[instruction.Count++] = operand;
                }
            }

            void copy(const Operand& to, const Operand& from)
            {
                MachineInstruction& instruction = add(Kind::Copy);
                instruction.Operands[0] = to;
                instruction.Operands[1] = from;
                instruction.Count = 2;
            }

            // Regions: from the block's start, and from wherever title state was at its
            // homes and may have changed there.

            void restart()
            {
                // With based addresses, R9 is ESP plus the base, which is 4 GB aligned: ESP is
                // its low half, read once the other registers are out of their homes.
                constexpr std::uint32_t OrderTable[RegisterCount] = { slots::EAX, slots::ECX, slots::EDX, slots::EBX, slots::EBP, slots::ESI, slots::EDI, slots::ESP };
                for (const std::uint32_t slot : OrderTable)
                {
                    const std::uint32_t reg = newRegister(RegisterClass::General, HomeTable[slot]);
                    if (slot == slots::ESP && m_Based)
                    {
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), x86::r9d });
                    }
                    else
                    {
                        copy(gpOf(reg, 64), x86::gpq(HomeTable[slot]));
                    }
                    m_Entry[slot] = reg;
                    m_Slot[slot] = AtEntry;
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    m_Held[flag] = {};
                    m_FlagSlot[flag] = AtEntry;
                }
            }

            // Title state to its homes: the registers by copies, the flags as RFLAGS must
            // already hold them.
            bool home()
            {
                markPending();
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if (!holdsCurrent(flag))
                    {
                        return failed(m_Held[flag].Instruction != Nothing ? m_Held[flag].Instruction : m_Instruction);
                    }
                }
                // Every value first, then the copies: values computed only now read
                // registers the copies may write.
                std::array<std::uint32_t, RegisterCount> regs{};
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    const std::optional<std::uint32_t> reg = slotRegister(slot);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    regs[slot] = *reg;
                }
                for (std::uint32_t slot = 0; slot < RegisterCount; slot++)
                {
                    const std::uint32_t reg = regs[slot];
                    if (slot == slots::ESP && m_Based)
                    {
                        MachineInstruction& instruction = add(Kind::Instruction);
                        instruction.Id = x86::Inst::kIdLea;
                        instruction.Operands[0] = x86::r9;
                        instruction.Operands[1] = x86::ptr(x86::r12, gpOf(reg, 64));
                        instruction.Count = 2;
                    }
                    else
                    {
                        copy(x86::gpq(HomeTable[slot]), gpOf(reg, 64));
                    }
                }
                return true;
            }

            // The register of the slot's value, computed where it was put off.
            std::optional<std::uint32_t> slotRegister(std::uint32_t slot)
            {
                return m_Slot[slot] == AtEntry ? m_Entry[slot] : compute(m_Slot[slot]);
            }

            // Whether RFLAGS holds the value the flag's slot has now.
            bool holdsCurrent(std::uint32_t flag) const
            {
                const Held& held = m_Held[flag];
                const std::uint32_t current = m_FlagSlot[flag];
                switch (held.What)
                {
                case Held::Kind::Entry:
                    return current == AtEntry;
                case Held::Kind::Value:
                    return current == held.Op;
                case Held::Kind::Undefined:
                    return current == held.Op || (current != AtEntry && opOf(current).Source == m_Instructions[held.Instruction].Source);
                default:
                    return false;
                }
            }

            // Whether RFLAGS holds value for flag.
            bool holds(std::uint32_t flag, std::uint32_t value) const
            {
                const Held& held = m_Held[flag];
                const Op& op = opOf(value);
                if (op.Code == Opcode::GetState && op.Immediate == FlagSlotTable[flag])
                {
                    return held.What == Held::Kind::Entry;
                }
                return held.What == Held::Kind::Value && held.Op == value;
            }

            // Enters the title instruction at source.
            bool enter(Address source)
            {
                m_Source = source;
                const auto first = m_Instruction;
                std::uint32_t index = m_At == 0 ? 0 : m_Instruction + 1;
                while (index < m_Instructions.size() && m_Instructions[index].Source != source)
                {
                    // An instruction the passes left no ops of.
                    m_Instruction = index;
                    add(Kind::Begin);
                    index++;
                }
                if (index == m_Instructions.size())
                {
                    return failed(first);
                }
                m_Instruction = index;
                const BlockInstruction& instruction = m_Instructions[index];
                if (instruction.Barrier || instruction.Native)
                {
                    if (!home())
                    {
                        return false;
                    }
                    MachineInstruction& begin = add(Kind::Begin);
                    if (instruction.Barrier)
                    {
                        begin.Reads = AllHomes;
                        begin.Writes = ~RegisterMask{ 0 };
                    }
                    if (instruction.Native)
                    {
                        MachineInstruction& native = add(Kind::Native);
                        native.Reads = AllHomes;
                        native.Writes = ~RegisterMask{ 0 };
                    }
                    restart();
                    return true;
                }
                add(Kind::Begin);
                return true;
            }

            // Statements.

            bool statement(const Op& op)
            {
                const auto slot = static_cast<std::uint32_t>(op.Immediate);
                switch (op.Code)
                {
                case Opcode::GetState:
                    if (isRegisterSlot(slot))
                    {
                        const std::optional<std::uint32_t> reg = slotRegister(slot);
                        if (!reg)
                        {
                            return failed(m_Instruction);
                        }
                        m_Value[m_At] = *reg;
                        return true;
                    }
                    return flagOfSlot(slot).has_value() || failed(m_Instruction);
                case Opcode::SetState:
                    return setState(slot, op.Operands[0]);
                case Opcode::Load:
                    if (m_Foldable[m_At] || !m_Needed[m_At])
                    {
                        return true;
                    }
                    return compute(m_At).has_value() || failed(m_Instruction);
                case Opcode::Store:
                    return store(op);
                case Opcode::Barrier:
                    // Those of the instruction's start, which entering it handled.
                    return true;
                default:
                    if (bil::info(op.Code).Terminator)
                    {
                        return end(op);
                    }
                    // Pure ops are computed where they are used.
                    return true;
                }
            }

            bool setState(std::uint32_t slot, std::uint32_t value)
            {
                if (isRegisterSlot(slot))
                {
                    // Address arithmetic waits until it is read or goes home: LEA, which
                    // computes it then, leaves the flags alone, and its parts may fold
                    // into the addresses that read it meanwhile.
                    if (!deferrable(value) && !compute(value))
                    {
                        return failed(m_Instruction);
                    }
                    m_Slot[slot] = value;
                    return true;
                }
                const std::optional<std::uint32_t> flag = flagOfSlot(slot);
                if (!flag)
                {
                    return failed(m_Instruction);
                }
                const std::uint32_t at = m_GroupAt[m_At];
                if (at == Nothing || m_Groups[at].Kind == Form::None || m_Groups[at].Written[*flag] != value)
                {
                    return failed(m_Instruction);
                }
                if (!m_Groups[at].Emitted && !emitGroup(m_Groups[at]))
                {
                    return false;
                }
                m_FlagSlot[*flag] = value;
                return true;
            }

            bool store(const Op& op)
            {
                const std::uint32_t value = op.Operands[1];
                const std::uint32_t width = widthOf(opOf(value).DataType);
                if (width > 32)
                {
                    return failed(m_Instruction);
                }
                std::optional<Operand> source;
                if (opOf(value).Code == Opcode::Const)
                {
                    source = Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(opOf(value).Immediate)));
                }
                else
                {
                    const std::optional<std::uint32_t> reg = compute(value);
                    if (!reg)
                    {
                        return failed(m_Instruction);
                    }
                    source = gpOf(*reg, width);
                }
                AddressForm form;
                const std::optional<x86::Mem> memory = memoryOf(op.Operands[0], width / 8, form);
                if (!memory)
                {
                    return failed(m_Instruction);
                }
                inst(x86::Inst::kIdMov, { *memory, *source });
                if (!form.Stack)
                {
                    pendMarks(form, width / 8);
                }
                return true;
            }

            // A store's marks, shared with the other stores through the same base and index
            // that lie within a page's length of it: the pages of the lowest one's first byte
            // and the highest one's last are then exactly the pages they wrote. Registers do
            // not change, so marking them all at once, before the block's state can be seen,
            // marks the same pages.
            void pendMarks(const AddressForm& form, std::uint32_t size)
            {
                const std::int64_t first = static_cast<std::int32_t>(form.Displacement);
                const std::int64_t end = first + size;
                const auto same = std::ranges::find_if(m_PendingMarks, [&](const PendingMarks& pending)
                {
                    return pending.Base == form.Base && pending.Index == form.Index && pending.Shift == form.Shift;
                });
                if (same != m_PendingMarks.end())
                {
                    const std::int64_t lowest = std::min(same->First, first);
                    const std::int64_t highest = std::max(same->End, end);
                    if (highest - lowest <= PageSize && lowest >= INT32_MIN && lowest <= INT32_MAX)
                    {
                        same->First = lowest;
                        same->End = highest;
                        return;
                    }
                    markPages(*same);
                    m_PendingMarks.erase(same);
                }
                m_PendingMarks.push_back({ .Base = form.Base, .Index = form.Index, .Shift = form.Shift, .First = first, .End = end });
            }

            void markPages(const PendingMarks& pending)
            {
                const AddressForm form{ .Base = pending.Base, .Index = pending.Index, .Shift = pending.Shift, .Displacement = static_cast<std::uint32_t>(pending.First) };
                const auto size = static_cast<std::uint64_t>(pending.End - pending.First);
                MachineInstruction& prepare = add(Kind::PreparePages);
                prepare.Operands[0] = titleAddress(form);
                prepare.Count = 1;
                prepare.Immediate = size;
                prepare.Writes = maskOf(x86::r8) | maskOf(x86::r11);
                MachineInstruction& mark = add(Kind::MarkPages);
                mark.Immediate = size;
                mark.Reads = maskOf(x86::r8) | maskOf(x86::r11);
            }

            void markPending()
            {
                for (const PendingMarks& pending : m_PendingMarks)
                {
                    markPages(pending);
                }
                m_PendingMarks.clear();
            }

            // The ways out.
            bool end(const Op& op)
            {
                std::optional<x86::CondCode> condition;
                if (op.Code == Opcode::Branch)
                {
                    condition = conditionOf(op.Operands[0]);
                    if (!condition)
                    {
                        return failed(m_Instruction);
                    }
                }
                const bool targetsValue = op.Code == Opcode::Indirect || op.Code == Opcode::CallIndirect || op.Code == Opcode::Return;
                std::optional<std::uint32_t> target;
                if (targetsValue)
                {
                    target = compute(op.Operands[0]);
                    if (!target)
                    {
                        return failed(m_Instruction);
                    }
                }
                if (!home())
                {
                    return false;
                }
                if (target)
                {
                    copy(x86::r14, gpOf(*target, 64));
                }
                constexpr std::pair<Opcode, Kind> EndingTable[] = {
                    { Opcode::Jump, Kind::Jump },
                    { Opcode::Branch, Kind::Branch },
                    { Opcode::Exit, Kind::Exit },
                    { Opcode::Indirect, Kind::Indirect },
                    { Opcode::Call, Kind::Call },
                    { Opcode::CallIndirect, Kind::Call },
                    { Opcode::Return, Kind::Return },
                    { Opcode::Stop, Kind::Stop },
                };
                Kind kind = Kind::Stop;
                for (const auto& [code, ending] : EndingTable)
                {
                    if (code == op.Code)
                    {
                        kind = ending;
                    }
                }
                MachineInstruction& ending = add(kind);
                ending.Reads = AllHomes | (target ? maskOf(x86::r14) : 0);
                ending.Target = static_cast<Address>(op.Immediate);
                ending.Other = op.Auxiliary;
                ending.Immediate = op.Immediate;
                ending.HasTarget = op.Code != Opcode::CallIndirect;
                if (condition)
                {
                    ending.Condition = *condition;
                }
                return true;
            }

            // Conditions, of the flags RFLAGS holds.
            std::optional<x86::CondCode> conditionOf(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                const auto flagOf = [&](std::uint32_t operand) -> std::uint32_t
                {
                    for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                    {
                        if (FlagConditionTable[flag] && holds(flag, operand))
                        {
                            return flag;
                        }
                    }
                    return Nothing;
                };
                if (const std::uint32_t flag = flagOf(value); flag != Nothing)
                {
                    return FlagConditionTable[flag];
                }
                if (op.Code == Opcode::Not)
                {
                    const std::optional<x86::CondCode> inner = conditionOf(op.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    return x86::negate_cond(*inner);
                }
                const std::uint32_t a = op.Code == Opcode::Xor || op.Code == Opcode::Or ? flagOf(op.Operands[0]) : Nothing;
                const std::uint32_t b = op.Code == Opcode::Xor || op.Code == Opcode::Or ? flagOf(op.Operands[1]) : Nothing;
                if (op.Code == Opcode::Xor && ((a == Sign && b == Overflow) || (a == Overflow && b == Sign)))
                {
                    return x86::CondCode::kL;
                }
                if (op.Code == Opcode::Or)
                {
                    if ((a == Carry && b == Zero) || (a == Zero && b == Carry))
                    {
                        return x86::CondCode::kBE;
                    }
                    if (a == Zero && conditionOf(op.Operands[1]) == x86::CondCode::kL)
                    {
                        return x86::CondCode::kLE;
                    }
                }
                return std::nullopt;
            }

            // Values.

            // The virtual register value is computed into, once.
            std::optional<std::uint32_t> compute(std::uint32_t value)
            {
                if (m_Value[value] != Nothing)
                {
                    return m_Value[value];
                }
                const Op& op = opOf(value);
                const std::uint32_t groupAt = m_GroupAt[value];
                if (groupAt != Nothing && m_Groups[groupAt].Kind != Form::None && m_Groups[groupAt].Result == value && !m_Groups[groupAt].Emitted)
                {
                    if (!emitGroup(m_Groups[groupAt]) || m_Value[value] == Nothing)
                    {
                        return std::nullopt;
                    }
                    return m_Value[value];
                }
                const std::uint32_t width = widthOf(op.DataType);
                if (width > 32 || m_Covered[value])
                {
                    return std::nullopt;
                }
                const std::uint8_t hint = m_FinalSlot[value] != Nothing ? HomeTable[m_FinalSlot[value]] : 0xFF;
                const auto fresh = [&]
                {
                    return newRegister(RegisterClass::General, hint);
                };
                std::uint32_t reg = Nothing;
                switch (op.Code)
                {
                case Opcode::Const:
                    reg = fresh();
                    inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(static_cast<std::int64_t>(static_cast<std::uint32_t>(op.Immediate))) });
                    break;
                case Opcode::Load: {
                    AddressForm form;
                    const std::optional<x86::Mem> memory = memoryOf(op.Operands[0], width / 8, form);
                    if (!memory)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(width == 32 ? x86::Inst::kIdMov : x86::Inst::kIdMovzx, { gpOf(reg, 32), *memory });
                    break;
                }
                case Opcode::Add:
                case Opcode::Sub: {
                    // LEA, which leaves the flags alone, where it can compute it.
                    if (width == 32)
                    {
                        AddressForm form;
                        if (splittable(value) && split(value, form))
                        {
                            reg = fresh();
                            inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                            break;
                        }
                    }
                    return clobbering(value);
                }
                case Opcode::And:
                case Opcode::Or:
                case Opcode::Xor:
                case Opcode::Neg:
                    return clobbering(value);
                case Opcode::Not: {
                    const std::optional<std::uint32_t> source = compute(op.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*source, 64));
                    inst(x86::Inst::kIdNot, { gpOf(reg, width) });
                    break;
                }
                case Opcode::Truncate:
                case Opcode::Extract: {
                    if (op.Code == Opcode::Extract && op.Immediate != 0)
                    {
                        return extractHigh(value);
                    }
                    if (op.Code == Opcode::Extract && op.Auxiliary != width && op.Auxiliary != 8 && op.Auxiliary != 16)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> source = compute(op.Operands[0]);
                    if (!source)
                    {
                        return std::nullopt;
                    }
                    if (op.Code == Opcode::Truncate || op.Auxiliary == width)
                    {
                        // The low bits of the register the value is in.
                        reg = *source;
                        break;
                    }
                    reg = fresh();
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(*source, op.Auxiliary) });
                    break;
                }
                case Opcode::ZeroExtend:
                case Opcode::SignExtend: {
                    const Op& source = opOf(op.Operands[0]);
                    const std::uint32_t from = widthOf(source.DataType);
                    if (source.DataType == Type::I1)
                    {
                        if (op.Code != Opcode::ZeroExtend)
                        {
                            return std::nullopt;
                        }
                        const std::optional<x86::CondCode> condition = conditionOf(op.Operands[0]);
                        if (!condition)
                        {
                            return std::nullopt;
                        }
                        reg = fresh();
                        inst(x86::Inst::kIdMov, { gpOf(reg, 32), Imm(0) });
                        inst(setccOf(*condition), { gpOf(reg, 8) });
                        break;
                    }
                    const InstId id = op.Code == Opcode::ZeroExtend ? x86::Inst::kIdMovzx : x86::Inst::kIdMovsx;
                    if (from == width)
                    {
                        reg = *compute(op.Operands[0]);
                        break;
                    }
                    if (source.Code == Opcode::Load && m_Foldable[op.Operands[0]])
                    {
                        AddressForm form;
                        const std::optional<x86::Mem> memory = memoryOf(source.Operands[0], from / 8, form);
                        if (!memory)
                        {
                            return std::nullopt;
                        }
                        reg = fresh();
                        inst(id, { gpOf(reg, width < 32 ? 32 : width), *memory });
                        break;
                    }
                    const std::optional<std::uint32_t> inner = compute(op.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    inst(id, { gpOf(reg, 32), gpOf(*inner, from) });
                    break;
                }
                case Opcode::Insert: {
                    // A register's low byte or word replaced.
                    if (op.Immediate != 0 || (op.Auxiliary != 8 && op.Auxiliary != 16) || width != 32)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> whole = compute(op.Operands[0]);
                    if (!whole)
                    {
                        return std::nullopt;
                    }
                    const std::optional<Operand> part = operandOf(op.Operands[1], op.Auxiliary, true, true);
                    if (!part)
                    {
                        return std::nullopt;
                    }
                    // The part's operation, done in place.
                    if (m_Value[value] != Nothing)
                    {
                        return m_Value[value];
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*whole, 64));
                    inst(x86::Inst::kIdMov, { gpOf(reg, op.Auxiliary), *part });
                    break;
                }
                case Opcode::Select: {
                    const std::optional<x86::CondCode> condition = conditionOf(op.Operands[0]);
                    if (!condition || width < 16)
                    {
                        return std::nullopt;
                    }
                    const std::optional<std::uint32_t> otherwise = compute(op.Operands[2]);
                    const std::optional<Operand> chosen = operandOf(op.Operands[1], width, false, true);
                    if (!otherwise || !chosen)
                    {
                        return std::nullopt;
                    }
                    reg = fresh();
                    copy(gpOf(reg, 64), gpOf(*otherwise, 64));
                    inst(cmovOf(*condition), { gpOf(reg, width), *chosen });
                    break;
                }
                default:
                    return std::nullopt;
                }
                m_Value[value] = reg;
                return reg;
            }

            static InstId setccOf(x86::CondCode condition)
            {
                return x86::Inst::setcc_from_cond(condition);
            }

            static InstId cmovOf(x86::CondCode condition)
            {
                return x86::Inst::cmovcc_from_cond(condition);
            }

            // An arithmetic op whose flags no title instruction reads: its host instruction,
            // which leaves RFLAGS as nothing may read it.
            std::optional<std::uint32_t> clobbering(std::uint32_t value)
            {
                const Op& op = opOf(value);
                const std::uint32_t width = widthOf(op.DataType);
                constexpr std::pair<Opcode, InstId> ClobberingTable[] = {
                    { Opcode::Add, x86::Inst::kIdAdd },
                    { Opcode::Sub, x86::Inst::kIdSub },
                    { Opcode::And, x86::Inst::kIdAnd },
                    { Opcode::Or, x86::Inst::kIdOr },
                    { Opcode::Xor, x86::Inst::kIdXor },
                    { Opcode::Neg, x86::Inst::kIdNeg },
                };
                InstId id = x86::Inst::kIdNone;
                for (const auto& [code, form] : ClobberingTable)
                {
                    if (code == op.Code)
                    {
                        id = form;
                    }
                }
                std::optional<Operand> right;
                if (op.Code != Opcode::Neg)
                {
                    right = operandOf(op.Operands[1], width, true, true);
                    if (!right)
                    {
                        return std::nullopt;
                    }
                }
                const std::optional<std::uint32_t> reg = twoAddress(id, value, op.Operands[0], op.Code == Opcode::Neg ? Nothing : op.Operands[1], width, right);
                garble(AllFlags);
                return reg;
            }

            // Host instruction id on a copy of left, with right, the operand of value right
            // where it has one; the copy becomes result. Where result goes back into the low
            // byte or word of the register left was taken from, the copy is of that whole
            // register, which becomes the Insert's value too; where right is left, the copy
            // is both operands, so that left need not outlive it.
            std::optional<std::uint32_t> twoAddress(InstId id, std::uint32_t result, std::uint32_t left, std::uint32_t rightValue, std::uint32_t width, const std::optional<Operand>& right)
            {
                const std::uint32_t inserted = result != Nothing ? m_InsertedInto[result] : Nothing;
                const bool inPlace = inserted != Nothing && m_Value[inserted] == Nothing && width < 32 && isLowPartOf(left, opOf(inserted).Operands[0], width);
                const std::uint32_t target = inPlace ? inserted : result;
                const std::optional<std::uint32_t> source = compute(inPlace ? opOf(inserted).Operands[0] : left);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint8_t hint = target != Nothing && m_FinalSlot[target] != Nothing ? HomeTable[m_FinalSlot[target]] : 0xFF;
                const std::uint32_t reg = newRegister(RegisterClass::General, hint);
                copy(gpOf(reg, 64), gpOf(*source, 64));
                if (rightValue == Nothing)
                {
                    inst(id, { gpOf(reg, width) });
                }
                else if (rightValue == left && right->is_reg())
                {
                    inst(id, { gpOf(reg, width), gpOf(reg, width) });
                }
                else
                {
                    inst(id, { gpOf(reg, width), *right });
                }
                if (result != Nothing)
                {
                    m_Value[result] = reg;
                }
                if (inPlace)
                {
                    m_Value[inserted] = reg;
                }
                return reg;
            }

            // RFLAGS no longer holds those flags: the current instruction's code changed
            // them.
            void garble(std::uint8_t flags)
            {
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    if ((flags & bitOf(flag)) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Op = Nothing, .Instruction = m_Instruction };
                    }
                }
            }

            // value as an operand of width bits: an immediate, a memory operand where its
            // load folds, or its register.
            std::optional<Operand> operandOf(std::uint32_t value, std::uint32_t width, bool immediate, bool memory)
            {
                const Op& op = opOf(value);
                if (immediate && op.Code == Opcode::Const && m_Value[value] == Nothing)
                {
                    return Imm(static_cast<std::int64_t>(static_cast<std::int32_t>(static_cast<std::uint32_t>(op.Immediate))));
                }
                if (memory && op.Code == Opcode::Load && m_Foldable[value] && m_Value[value] == Nothing)
                {
                    AddressForm form;
                    std::optional<x86::Mem> mem = memoryOf(op.Operands[0], width / 8, form);
                    if (!mem)
                    {
                        return std::nullopt;
                    }
                    return *mem;
                }
                const std::optional<std::uint32_t> reg = compute(value);
                if (!reg)
                {
                    return std::nullopt;
                }
                return gpOf(*reg, width);
            }

            // The flags group's host instruction.
            bool emitGroup(Group& group)
            {
                group.Emitted = true;
                const FormInfo& info = infoOf(group.Kind);
                const std::uint32_t width = widthOf(opOf(group.Left).DataType);
                if (group.CarryIn != Nothing && !holds(Carry, group.CarryIn))
                {
                    return failed(m_Held[Carry].Instruction != Nothing ? m_Held[Carry].Instruction : m_Instruction);
                }
                const bool needed = group.Result != Nothing && m_Needed[group.Result];
                const bool unary = group.Kind == Form::Increment || group.Kind == Form::Decrement || group.Kind == Form::Negate;
                std::optional<Operand> right;
                if (!unary)
                {
                    right = operandOf(group.Right, width, true, true);
                    if (!right)
                    {
                        return failed(m_Instruction);
                    }
                }
                if (!needed && (group.Kind == Form::Sub || group.Kind == Form::And))
                {
                    // CMP and TEST, whose left operand may be memory where the right is
                    // not.
                    const bool rightInMemory = right->is_mem();
                    const std::optional<Operand> left = operandOf(group.Left, width, false, !rightInMemory);
                    if (!left)
                    {
                        return failed(m_Instruction);
                    }
                    Operand second = *right;
                    Operand first = *left;
                    if (group.Kind == Form::And && first.is_reg() && second.is_mem())
                    {
                        std::swap(first, second);
                    }
                    inst(group.Kind == Form::Sub ? x86::Inst::kIdCmp : x86::Inst::kIdTest, { first, second });
                }
                else if (!twoAddress(info.Id, group.Result, group.Left, unary ? Nothing : group.Right, width, right))
                {
                    return failed(m_Instruction);
                }
                for (std::uint32_t flag = 0; flag < FlagCount; flag++)
                {
                    const std::uint8_t bit = bitOf(flag);
                    if ((info.Defined & bit) != 0 && group.Written[flag] != Nothing)
                    {
                        m_Held[flag] = { .What = Held::Kind::Value, .Op = group.Written[flag], .Instruction = m_Instruction };
                    }
                    else if ((info.Undefined & bit) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Undefined, .Op = m_FlagSlot[flag], .Instruction = m_Instruction };
                    }
                    else if ((info.Defined & bit) != 0)
                    {
                        m_Held[flag] = { .What = Held::Kind::Garbage, .Op = Nothing, .Instruction = m_Instruction };
                    }
                }
                return true;
            }

            // Addresses.

            bool place(AddressForm& form, std::uint32_t value, std::uint32_t shift)
            {
                if (shift == 0 && form.Base == Nothing)
                {
                    form.Base = value;
                    return true;
                }
                if (form.Index == Nothing)
                {
                    form.Index = value;
                    form.Shift = shift;
                    return true;
                }
                return false;
            }

            // Whether value is ESP's, as the instruction starts or after it moves.
            bool isStackValue(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                return (op.Code == Opcode::GetState && op.Immediate == slots::ESP) || m_Slot[slots::ESP] == value;
            }

            // A byte or word from above bit 0, as AH and its kind: RORX brings it to the
            // bottom without changing the flags.
            std::optional<std::uint32_t> extractHigh(std::uint32_t value)
            {
                const Op& op = opOf(value);
                const std::uint32_t width = widthOf(op.DataType);
                const std::uint32_t field = op.Auxiliary;
                if (!m_BMI2 || (field != 8 && field != 16) || op.Immediate + field > widthOf(opOf(op.Operands[0]).DataType) || width < field)
                {
                    return std::nullopt;
                }
                const std::optional<std::uint32_t> source = compute(op.Operands[0]);
                if (!source)
                {
                    return std::nullopt;
                }
                const std::uint8_t hint = m_FinalSlot[value] != Nothing ? HomeTable[m_FinalSlot[value]] : 0xFF;
                const std::uint32_t reg = newRegister(RegisterClass::General, hint);
                inst(x86::Inst::kIdRorx, { gpOf(reg, 32), gpOf(*source, 32), Imm(static_cast<std::int64_t>(op.Immediate)) });
                if (width > field)
                {
                    inst(x86::Inst::kIdMovzx, { gpOf(reg, 32), gpOf(reg, field) });
                }
                m_Value[value] = reg;
                return reg;
            }

            // Whether part is whole's low width bits.
            bool isLowPartOf(std::uint32_t part, std::uint32_t whole, std::uint32_t width) const
            {
                const Op& op = opOf(part);
                if (op.Operands[0] != whole || widthOf(op.DataType) != width)
                {
                    return false;
                }
                return op.Code == Opcode::Truncate || (op.Code == Opcode::Extract && op.Immediate == 0);
            }

            // Whether value can be computed later by one LEA, from values already in
            // registers and constants.
            bool deferrable(std::uint32_t value) const
            {
                if (m_Value[value] != Nothing)
                {
                    return true;
                }
                std::uint32_t registers = 0;
                return opOf(value).DataType == Type::I32 && !m_Covered[value] && splittable(value) && fitsLEA(value, registers);
            }

            bool fitsLEA(std::uint32_t value, std::uint32_t& registers) const
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::Const)
                {
                    return true;
                }
                if (m_Value[value] != Nothing)
                {
                    return ++registers <= 2;
                }
                if (op.DataType != Type::I32 || m_Covered[value] || !splittable(value))
                {
                    return false;
                }
                const std::uint32_t groupAt = m_GroupAt[value];
                if (groupAt != Nothing && m_Groups[groupAt].Kind != Form::None && m_Groups[groupAt].Result == value)
                {
                    return false;
                }
                if (op.Code == Opcode::Add)
                {
                    return fitsLEA(op.Operands[0], registers) && fitsLEA(op.Operands[1], registers);
                }
                return fitsLEA(op.Operands[0], registers);
            }

            // Whether value is an address's arithmetic: an Add, or a Sub of a constant.
            bool splittable(std::uint32_t value) const
            {
                const Op& op = opOf(value);
                return op.Code == Opcode::Add || (op.Code == Opcode::Sub && opOf(op.Operands[1]).Code == Opcode::Const);
            }

            // value, which is splittable, as base, index and displacement from its operands.
            bool split(std::uint32_t value, AddressForm& form)
            {
                const Op& op = opOf(value);
                if (op.Code == Opcode::Add)
                {
                    return address(op.Operands[0], form) && address(op.Operands[1], form);
                }
                form.Displacement -= static_cast<std::uint32_t>(opOf(op.Operands[1]).Immediate);
                return address(op.Operands[0], form);
            }

            // value as base, index and displacement: what is not an address's arithmetic is
            // computed into registers.
            bool address(std::uint32_t value, AddressForm& form)
            {
                const Op& op = opOf(value);
                if (op.DataType != Type::I32)
                {
                    return false;
                }
                if (op.Code == Opcode::Const)
                {
                    form.Displacement += static_cast<std::uint32_t>(op.Immediate);
                    return true;
                }
                if (m_Value[value] == Nothing && !m_Covered[value] && splittable(value))
                {
                    return split(value, form);
                }
                const std::optional<std::uint32_t> reg = compute(value);
                if (!reg)
                {
                    return false;
                }
                if (isStackValue(value) && form.Base == Nothing)
                {
                    form.Stack = true;
                }
                return place(form, *reg, 0);
            }

            // As LEA computes it, from 64-bit registers: the low 32 bits are the title's
            // address, wrapped as the title's.
            x86::Mem wideAddress(const AddressForm& form) const
            {
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                if (form.Base != Nothing && form.Index != Nothing)
                {
                    return x86::ptr(gpOf(form.Base, 64), gpOf(form.Index, 64), form.Shift, displacement);
                }
                if (form.Base != Nothing)
                {
                    return x86::ptr(gpOf(form.Base, 64), displacement);
                }
                const auto absolute = static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
                if (form.Index != Nothing)
                {
                    return x86::ptr_abs(absolute, gpOf(form.Index, 64), form.Shift);
                }
                return x86::ptr_abs(absolute);
            }

            x86::Mem titleAddress(const AddressForm& form) const
            {
                return wideAddress(form);
            }

            // The title memory at address, of size bytes.
            std::optional<x86::Mem> memoryOf(std::uint32_t value, std::uint32_t size, AddressForm& form)
            {
                if (!address(value, form))
                {
                    return std::nullopt;
                }
                form.Stack = form.Stack && form.Index == Nothing;
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                // The stack's addresses never wrap around 4 GB.
                if (form.Stack)
                {
                    if (m_Based)
                    {
                        return x86::ptr(x86::r12, gpOf(form.Base, 64), 0, displacement, size);
                    }
                    return x86::ptr(gpOf(form.Base, 64), displacement, size);
                }
                const bool registers = form.Base != Nothing || form.Index != Nothing;
                if (!m_Based)
                {
                    if (form.Base != Nothing && form.Index != Nothing)
                    {
                        return x86::ptr(gpOf(form.Base, 32), gpOf(form.Index, 32), form.Shift, displacement, size);
                    }
                    if (form.Base != Nothing)
                    {
                        return x86::ptr(gpOf(form.Base, 32), displacement, size);
                    }
                    if (form.Index != Nothing)
                    {
                        return x86::ptr_abs(form.Displacement, gpOf(form.Index, 32), form.Shift, size);
                    }
                    if (displacement >= 0)
                    {
                        return x86::ptr_abs(form.Displacement, size);
                    }
                }
                else
                {
                    const bool shortDisplacement = displacement > -0x10000 && displacement < 0x10000;
                    if (form.Base != Nothing && form.Index == Nothing && shortDisplacement)
                    {
                        return x86::ptr(x86::r12, gpOf(form.Base, 64), 0, displacement, size);
                    }
                    if (!registers && displacement >= 0)
                    {
                        return x86::ptr(x86::r12, displacement, size);
                    }
                }
                // The address computed into a register of its own.
                const std::uint32_t reg = newRegister(RegisterClass::General);
                inst(x86::Inst::kIdLea, { gpOf(reg, 32), wideAddress(form) });
                form = { .Base = reg, .Index = Nothing, .Shift = 0, .Displacement = 0, .Stack = false };
                if (m_Based)
                {
                    return x86::ptr(x86::r12, gpOf(reg, 64), 0, 0, size);
                }
                return x86::ptr(gpOf(reg, 32), 0, size);
            }

            const bil::Block& m_Block;
            const std::vector<Op>& m_Ops;
            std::span<const BlockInstruction> m_Instructions;
            bool m_Based;
            bool m_BMI2;
            MachineBlock& m_Code;

            std::uint32_t m_At = 0;
            Address m_Source = 0;
            std::uint32_t m_Instruction = 0;
            std::uint32_t m_Failed = 0;

            // Kept from block to block, so that selection stops allocating once they have
            // grown.
            static thread_local inline std::vector<std::uint32_t> s_Value;
            static thread_local inline std::vector<bool> s_Covered;
            static thread_local inline std::vector<bool> s_Needed;
            static thread_local inline std::vector<bool> s_Foldable;
            static thread_local inline std::vector<std::uint32_t> s_FinalSlot;
            static thread_local inline std::vector<Group> s_Groups;
            static thread_local inline std::vector<PendingMarks> s_PendingMarks;
            static thread_local inline std::vector<std::uint32_t> s_GroupAt;
            static thread_local inline std::vector<std::uint32_t> s_InsertedInto;

            std::vector<std::uint32_t>& m_Value = s_Value;
            std::vector<bool>& m_Covered = s_Covered;
            std::vector<bool>& m_Needed = s_Needed;
            std::vector<bool>& m_Foldable = s_Foldable;
            std::vector<std::uint32_t>& m_FinalSlot = s_FinalSlot;
            std::vector<Group>& m_Groups = s_Groups;
            std::vector<PendingMarks>& m_PendingMarks = s_PendingMarks;
            std::vector<std::uint32_t>& m_GroupAt = s_GroupAt;
            // The Insert that puts each value into a register's low byte or word, if any.
            std::vector<std::uint32_t>& m_InsertedInto = s_InsertedInto;

            std::array<std::uint32_t, RegisterCount> m_Entry{};
            std::array<std::uint32_t, RegisterCount> m_Slot{};
            std::array<Held, FlagCount> m_Held{};
            std::array<std::uint32_t, FlagCount> m_FlagSlot{};
        };
    }

    bool selectable(const bil::Block& block, std::uint32_t first, std::uint32_t end) noexcept
    {
        for (std::uint32_t i = first; i < end; i++)
        {
            const Op& op = block.Ops[i];
            if (std::ranges::find(SelectableTable, op.Code) == std::end(SelectableTable))
            {
                return false;
            }
            const auto slot = static_cast<std::uint32_t>(op.Immediate);
            if ((op.Code == Opcode::GetState || op.Code == Opcode::SetState) && !isRegisterSlot(slot) && !flagOfSlot(slot))
            {
                return false;
            }
            if (op.DataType == Type::I64 || op.DataType == Type::V128 || op.DataType == Type::F32 || op.DataType == Type::F64)
            {
                return false;
            }
        }
        return true;
    }

    std::optional<std::uint32_t> selectBlock(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, bool bmi2, MachineBlock& code)
    {
        BlockSelector selector(block, instructions, based, bmi2, code);
        return selector.select();
    }
}
