#include "lower/amd64/Form.hpp"

#include "lower/Division.hpp"
#include "lower/Gathering.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"
#include "memory/WriteWatch.hpp"
#include "translate/HostFeatures.hpp"

#include <bjit/Memory.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace bjit::lower::amd64
{
    namespace
    {
        // What a form costs: the instructions it expands to, at most.
        constexpr std::uint32_t OneInstruction = 1;
        constexpr std::uint32_t TwoInstructions = 2;
        constexpr std::uint32_t ThreeInstructions = 3;
        constexpr std::uint32_t FourInstructions = 4;
        constexpr std::uint32_t FiveInstructions = 5;
        constexpr std::uint32_t SixInstructions = 6;
        constexpr std::uint32_t SevenInstructions = 7;
        constexpr std::uint32_t TwelveInstructions = 12;
        constexpr std::uint32_t ThirteenInstructions = 13;

        // The widths amd64 computes in: a write of the narrower clears the register's other
        // bits.
        constexpr std::uint8_t HalfWidth = 32;
        constexpr std::uint8_t FullWidth = 64;
        // A byte's: what a flag's home is, and what a condition sets.
        constexpr std::uint8_t ByteWidth = 8;
        // The operands a form reads from the host's flags where they are in them: the
        // condition, operand 0, of the forms that read one.
        constexpr std::uint8_t NoConditionRead = 0;
        constexpr std::uint8_t ConditionRead = 1u << 0;

        // Of an instruction that has only labels.
        constexpr std::uint8_t NoWidth = 0;

        // The bits an instruction computes a value of type in: a type narrower than 32
        // bits is computed in 32, and narrowed after where the instruction leaves bits
        // above its own.
        constexpr std::uint8_t computedWidth(bil::Type type) noexcept
        {
            return bil::bitWidth(type) > HalfWidth ? FullWidth : HalfWidth;
        }

        // The low width bits, set.
        constexpr std::uint64_t lowBits(unsigned width) noexcept
        {
            return width >= FullWidth ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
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

        // The operation's operand, or the value whose low bits it extracts where its form
        // reads that in its place (Demand::Narrowed): its instruction reads only those.
        Operand operandOf(const CoverSource& source, std::uint32_t index, std::uint32_t operand, const CoverTarget& target)
        {
            if (operand < 2 && index < target.Wanted.Narrowed.size() && target.Wanted.Narrowed[index][operand] != Demand::NoFold)
            {
                return virtualOperand(target.RegisterOf[target.Wanted.Narrowed[index][operand]], Access::Read);
            }
            return virtualOperand(target.RegisterOf[source.Code.Operations[index].Operands[operand]], Access::Read);
        }

        // Whether the form reads an operand of the operation in place of the low bits it
        // extracts: its instruction is then of the operation's own bits.
        bool narrowedAt(std::uint32_t index, const CoverTarget& target)
        {
            return index < target.Wanted.Narrowed.size() && (target.Wanted.Narrowed[index][0] != Demand::NoFold || target.Wanted.Narrowed[index][1] != Demand::NoFold);
        }

        // The constant that the operation's operand at position is, as an instruction of
        // width bits holds one: an integer's, sign-extended from those bits, and of 64,
        // one that is its low 32 sign-extended. None of any other operand.
        std::optional<std::int64_t> immediateAt(const CoverSource& source, std::uint32_t index, std::uint32_t position, unsigned width)
        {
            const bil::Operation& operand = source.Code.Operations[source.Code.Operations[index].Operands[position]];
            if (operand.Code != bil::Opcode::Const || !bil::isIn(operand.DataType, bil::BitTypeMask))
            {
                return std::nullopt;
            }
            if (width >= FullWidth)
            {
                const auto whole = static_cast<std::int64_t>(operand.Immediate);
                return whole == static_cast<std::int32_t>(whole) ? std::optional(whole) : std::nullopt;
            }
            const std::uint64_t sign = std::uint64_t{ 1 } << (width - 1);
            return static_cast<std::int64_t>(((operand.Immediate & lowBits(width)) ^ sign) - sign);
        }

        // The operation's operand at position, for an instruction of width bits that may
        // hold an immediate there: the constant it is, where the block's forms take
        // constants so, else its register. The form's ImmediatesRead says the same.
        Operand readOf(const CoverSource& source, std::uint32_t index, std::uint32_t position, unsigned width, const CoverTarget& target)
        {
            if (target.Immediates)
            {
                if (const std::optional<std::int64_t> immediate = immediateAt(source, index, position, width))
                {
                    // One wider than a byte is longer than the register another form
                    // made of it already.
                    const bool shortest = width == ByteWidth || (*immediate >= INT8_MIN && *immediate <= INT8_MAX);
                    const std::uint32_t made = target.RegisterOf[source.Code.Operations[index].Operands[position]];
                    if (shortest || made == NoRegister)
                    {
                        return immediateOperand(*immediate);
                    }
                    return virtualOperand(made, Access::Read);
                }
            }
            return operandOf(source, index, position, target);
        }

        // Of ImmediatesRead: operand 1.
        constexpr std::uint8_t SecondImmediate = 1u << 1;

        // Of Form::FoldsLoad: operand 0, and operand 1.
        constexpr std::uint8_t FirstOperand = 1u << 0;
        constexpr std::uint8_t SecondOperand = 1u << 1;

        // The flags the operation's operand'th operand is in, an i1 that the form which
        // made it left there.
        FlagRead heldOf(const CoverSource& source, std::uint32_t index, std::uint32_t operand, const CoverTarget& target)
        {
            return target.ConditionOf[source.Code.Operations[index].Operands[operand]];
        }

        // The same flags, read for where the value is clear.
        constexpr FlagRead clearOf(FlagRead held) noexcept
        {
            return { .Flags = held.Flags, .Condition = conditionOf(oppositeOf(static_cast<Condition>(held.Condition))) };
        }

        // The type of the operation's operand'th operand.
        bil::Type operandType(const CoverSource& source, std::uint32_t index, std::uint32_t operand)
        {
            return source.Code.Operations[source.Code.Operations[index].Operands[operand]].DataType;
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

        // A shift of reg by count bits, where there are any to shift by.
        void shift(Builder& out, Code direction, std::uint8_t width, std::uint32_t reg, unsigned count, std::uint32_t index)
        {
            if (count != 0)
            {
                out.host(codeOf(direction), width, { virtualOperand(reg, Access::ReadWrite), immediateOperand(count) }, index);
            }
        }

        template <bil::TypeMask Types>
        bool computes(const CoverSource& source, std::uint32_t index)
        {
            return bil::isIn(source.Code.Operations[index].DataType, Types);
        }

        // Whether the operation's operands are of one of Types: a comparison's, whose
        // result is an i1 whatever it compares.
        template <bil::TypeMask Types>
        bool compares(const CoverSource& source, std::uint32_t index)
        {
            return bil::isIn(operandType(source, index, 0), Types);
        }

        // Whether the operation is of Types and an i32, its operand 1 loaded: the load its
        // instruction may read as its memory operand, of the bits it computes in.
        template <bil::TypeMask Types>
        bool computesLoaded(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return computes<Types & bil::maskOf(bil::Type::I32)>(source, index) && bil::operandCount(operation) > 1 && source.Code.Operations[operation.Operands[1]].Code == bil::Opcode::Load;
        }

        // Whether the operation's slot is of an integer type: an i1's is a bit of a byte.
        bool accessesInteger(const CoverSource& source, std::uint32_t index)
        {
            return bil::isIn(slotOf(source, index).DataType, bil::IntegerTypeMask);
        }

        bool accessesBit(const CoverSource& source, std::uint32_t index)
        {
            return slotOf(source, index).DataType == bil::Type::I1;
        }

        // mov, of the 32 bits that hold the constant where they do: the write clears the
        // register's other 32. Nothing, where every form that reads the constant takes it
        // as an immediate.
        void expandConstant(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (!target.Wanted.Registered[index])
            {
                return;
            }
            const std::uint64_t value = source.Code.Operations[index].Immediate;
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::Mov), value > UINT32_MAX ? FullWidth : HalfWidth, { virtualOperand(result, Access::Write), immediateOperand(static_cast<std::int64_t>(value)) }, index);
        }

        // How many bytes the slot is: an i1's, the byte its bit is in.
        std::uint8_t sizeOf(const bil::Slot& slot)
        {
            return static_cast<std::uint8_t>((bil::bitWidth(slot.DataType) + 7) / 8);
        }

        // The bytes of the slot's home, for the operation at index to read, or to write
        // too: guest state is there from here.
        Memory homeOf(const CoverSource& source, const bil::Slot& slot, CoverTarget& target, bool written, std::uint32_t index)
        {
            contextPart(source, target, slot.Home.Offset, sizeOf(slot), written, index);
            return hostMemory(source.Target.Context, static_cast<std::int32_t>(slot.Home.Offset), sizeOf(slot));
        }

        // The register the slot is in within the block, where it is a part of guest state
        // that stays in its home there, for the operation at index to read, or to write.
        std::optional<HostRegister> residentOf(const CoverSource& source, const bil::Slot& slot, CoverTarget& target, bool written, std::uint32_t index)
        {
            return residentPart(source, target, slot.Home.Offset, sizeOf(slot), written, index);
        }

        // A copy from the register the slot is in; else mov from the slot's home, or
        // movzx where it is narrower than a register write.
        void expandGetState(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const unsigned width = bil::bitWidth(slot.DataType);
            const std::uint32_t result = define(source, index, target);
            if (const std::optional<HostRegister> resident = residentOf(source, slot, target, false, index))
            {
                target.Out.copy(virtualOperand(result, Access::Write), hostOperand(*resident, Access::Read), index);
                return;
            }
            const Memory home = homeOf(source, slot, target, false, index);
            target.Out.host(codeOf(width < NarrowestRegisterWrite ? Code::MovZeroExtend : Code::Mov), static_cast<std::uint8_t>(width), { virtualOperand(result, Access::Write), memoryOperand(home, Access::Read) }, index);
        }

        // A copy to the register the slot is in; else mov to the slot's home, of the
        // slot's bits, a constant as the mov's immediate, see setStateImmediates.
        void expandSetState(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const unsigned width = bil::bitWidth(slot.DataType);
            if (const std::optional<HostRegister> resident = residentOf(source, slot, target, true, index))
            {
                target.Out.copy(hostOperand(*resident, Access::Write), operandOf(source, index, 0, target), index);
                return;
            }
            const Memory home = homeOf(source, slot, target, true, index);
            target.Out.host(codeOf(Code::Mov), static_cast<std::uint8_t>(width), { memoryOperand(home, Access::Write), readOf(source, index, 0, width, target) }, index);
        }

        // Whether the operation's slot is a v128, or an f64 or an f32: an XMM register.
        bool accessesVector(const CoverSource& source, std::uint32_t index)
        {
            const bil::Type type = slotOf(source, index).DataType;
            return type == bil::Type::V128 || type == bil::Type::F64 || type == bil::Type::F32;
        }

        // A copy from the register the slot is in, or from its home's bytes.
        void expandGetStateVector(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const std::uint32_t result = define(source, index, target);
            if (const std::optional<HostRegister> resident = residentOf(source, slot, target, false, index))
            {
                target.Out.copy(virtualOperand(result, Access::Write), hostOperand(*resident, Access::Read), index);
                return;
            }
            target.Out.copy(virtualOperand(result, Access::Write), memoryOperand(homeOf(source, slot, target, false, index), Access::Read), index);
        }

        // A copy to the register the slot is in, or to its home's 16 bytes.
        void expandSetStateVector(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            if (const std::optional<HostRegister> resident = residentOf(source, slot, target, true, index))
            {
                target.Out.copy(hostOperand(*resident, Access::Write), operandOf(source, index, 0, target), index);
                return;
            }
            target.Out.copy(memoryOperand(homeOf(source, slot, target, true, index), Access::Write), operandOf(source, index, 0, target), index);
        }

        // The bits a vector instruction's registers are.
        constexpr std::uint8_t VectorWidth = 128;

        // Whether the operation is of a v128's f32 lanes. An f32 is in a vector register's
        // low 32 bits, whatever the rest of the register holds.
        bool takesSingleLane(const CoverSource& source, std::uint32_t index)
        {
            return static_cast<bil::LaneFormat>(source.Code.Operations[index].Auxiliary) == bil::LaneFormat::F32x4;
        }

        // The lowest lane is the vector's register, copied; another is brought there by
        // pshufd, which has the lane the immediate's low two bits pick lowest.
        void expandExtractSingle(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto lane = static_cast<std::int64_t>(source.Code.Operations[index].Immediate);
            const std::uint32_t result = define(source, index, target);
            if (lane == 0)
            {
                target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
                return;
            }
            target.Out.host(codeOf(Code::ShuffleDoublewords), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target), immediateOperand(lane) }, index);
        }

        // Whether it replaces the lowest f32 lane: movss between registers keeps the rest.
        bool insertsLowSingle(const CoverSource& source, std::uint32_t index)
        {
            return takesSingleLane(source, index) && source.Code.Operations[index].Immediate == 0;
        }

        void expandInsertLowSingle(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::MoveLowSingle), VectorWidth, { virtualOperand(result, Access::ReadWrite), operandOf(source, index, 1, target) }, index);
        }

        // Whether the value is the v128 constant zero.
        bool isZeroVector(const CoverSource& source, std::uint32_t value)
        {
            const bil::Operation& operation = source.Code.Operations[value];
            return operation.Code == bil::Opcode::Const && operation.DataType == bil::Type::V128 && operation.Immediate == 0;
        }

        bool makesZeroVector(const CoverSource& source, std::uint32_t index)
        {
            return isZeroVector(source, index);
        }

        // Whether it is a v128 xored with itself, which is zero.
        bool xorsItself(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return operation.DataType == bil::Type::V128 && operation.Operands[0] == operation.Operands[1];
        }

        // pxor. Nothing, where every form that reads the zero has it in its instruction.
        void expandZeroVector(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (!target.Wanted.Registered[index])
            {
                return;
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::ZeroVector), VectorWidth, { virtualOperand(result, Access::Write) }, index);
        }

        // What an operation of a v128's i32 or i64 lanes moves between a general register
        // and a vector's low bits by: movd, and movq.
        struct LaneMove
        {
            Code FromGeneral;
            Code ToGeneral;
            std::uint8_t Width;
        };

        constexpr LaneMove WordMove = { Code::MoveFromGeneral, Code::MoveToGeneral, HalfWidth };
        constexpr LaneMove QuadwordMove = { Code::MoveFromGeneralFull, Code::MoveToGeneralFull, FullWidth };

        template <bil::LaneFormat Format>
        bool takesLanes(const CoverSource& source, std::uint32_t index)
        {
            return static_cast<bil::LaneFormat>(source.Code.Operations[index].Auxiliary) == Format;
        }

        // An i32 or an i64 lane to a general register: the lowest by the move, another
        // brought lowest first, in a register of its own, by pshufd; Picks is its
        // immediate for each lane.
        template <LaneMove Move, std::array<std::uint8_t, 4> Picks>
        void expandExtractInteger(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint64_t lane = source.Code.Operations[index].Immediate;
            Operand from = operandOf(source, index, 0, target);
            if (lane != 0)
            {
                const std::uint32_t lowest = target.Out.add(bil::Type::V128);
                target.Out.host(codeOf(Code::ShuffleDoublewords), VectorWidth, { virtualOperand(lowest, Access::Write), from, immediateOperand(Picks[lane]) }, index);
                from = virtualOperand(lowest, Access::Read);
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Move.ToGeneral), Move.Width, { virtualOperand(result, Access::Write), from }, index);
        }

        // pshufd's immediate that has each i32 lane lowest, and each i64 lane's two.
        constexpr std::array<std::uint8_t, 4> WordPicks = { 0, 1, 2, 3 };
        constexpr std::array<std::uint8_t, 4> QuadwordPicks = { 0x4, 0xE, 0, 0 };

        // Whether it replaces the lowest i32 or i64 lane, or an i64x2's high one.
        template <bil::LaneFormat Format, std::uint64_t Lane>
        bool insertsLane(const CoverSource& source, std::uint32_t index)
        {
            return takesLanes<Format>(source, index) && source.Code.Operations[index].Immediate == Lane;
        }

        // Of ImmediatesRead: operand 0.
        constexpr std::uint8_t FirstImmediate = 1u << 0;

        // The vector a lowest lane is put in, the constant zero: the move clears the rest.
        std::uint8_t insertImmediates(const CoverSource& source, std::uint32_t index)
        {
            return isZeroVector(source, source.Code.Operations[index].Operands[0]) ? FirstImmediate : std::uint8_t{ 0 };
        }

        // The integer moved to a vector register, which is the result where the vector
        // it is put in is zero; else the vector with its low bits replaced by Merge,
        // movss between registers for an i32.
        template <LaneMove Move, Code Merge>
        void expandInsertLowInteger(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            if (target.Immediates && insertImmediates(source, index) != 0)
            {
                target.Out.host(codeOf(Move.FromGeneral), Move.Width, { virtualOperand(result, Access::Write), operandOf(source, index, 1, target) }, index);
                return;
            }
            const std::uint32_t moved = target.Out.add(bil::Type::V128);
            target.Out.host(codeOf(Move.FromGeneral), Move.Width, { virtualOperand(moved, Access::Write), operandOf(source, index, 1, target) }, index);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Merge), VectorWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(moved, Access::Read) }, index);
        }

        // An i64x2's high lane: the vector's low 64 bits kept, and the integer, moved to
        // a vector register, above them.
        void expandInsertHighQuadword(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t moved = target.Out.add(bil::Type::V128);
            target.Out.host(codeOf(Code::MoveFromGeneralFull), FullWidth, { virtualOperand(moved, Access::Write), operandOf(source, index, 1, target) }, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::UnpackLowQuadwords), VectorWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(moved, Access::Read) }, index);
        }

        // Whether it is an f32's arithmetic rounded in the guest's MXCSR as it is there,
        // the operand at Environment: the host's instruction computes by the host's
        // MXCSR, which then holds the guest's. In any other environment, the handler's.
        template <std::uint32_t Environment, bil::Type Float = bil::Type::F32>
        bool roundsSingle(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return operation.DataType == Float && isControlAt(source, source.Target.VectorControl.Register, operation.Operands[Environment], index);
        }

        // And an f64's, by the instructions of its low 64 bits.
        template <std::uint32_t Environment>
        bool roundsDouble(const CoverSource& source, std::uint32_t index)
        {
            return roundsSingle<Environment, bil::Type::F64>(source, index);
        }

        Memory accessedMemory(const CoverSource& source, std::uint32_t index, std::uint8_t size, const CoverTarget& target);

        // The vector whose lowest f32 lane the value extracts, where it is such an
        // extraction; NoFold otherwise.
        std::uint32_t lowLaneOf(const CoverSource& source, std::uint32_t value)
        {
            const bil::Operation& operation = source.Code.Operations[value];
            const bool lowest = operation.Code == bil::Opcode::ExtractLane && static_cast<bil::LaneFormat>(operation.Auxiliary) == bil::LaneFormat::F32x4 && operation.Immediate == 0;
            return lowest ? operation.Operands[0] : Demand::NoFold;
        }

        // Operand 1 of an operation that computes in place on a copy of operand 0, the result:
        // the result itself where the two are one value, which leaves the value free to be
        // where the result is, as SHUFPS XMM0, XMM0.
        Operand secondOf(const CoverSource& source, std::uint32_t index, std::uint32_t result, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return operation.Operands[0] == operation.Operands[1] ? virtualOperand(result, Access::Read) : operandOf(source, index, 1, target);
        }

        // Operand 1 as an instruction of width bits reads it, where Demand folds its load
        // in: the load's memory. None where it does not.
        std::optional<Operand> foldedLoad(const CoverSource& source, std::uint32_t index, std::uint8_t width, const CoverTarget& target)
        {
            const std::uint32_t load = target.Wanted.Loads[index];
            if (load == Demand::NoFold)
            {
                return std::nullopt;
            }
            return memoryOperand(accessedMemory(source, load, static_cast<std::uint8_t>(width / 8), target), Access::Read);
        }

        // The result becomes operand 0, then itself and operand 1 by Instruction, with
        // the guest's MXCSR in the host's. The instruction has the NaN of its first
        // operand where both are one, as bIL has: the operands keep their order. Operand
        // 1 loaded is the instruction's memory operand, where Demand folds the load in.
        //
        // Where operand 0 is a vector's lowest f32 lane, the result is a copy of that
        // vector: its other lanes are nothing to the f32, and an insert of the result back
        // into that lane is the same register (insertsComputedLane).
        template <Code Instruction>
        void expandRoundedBinary(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            controlHome(source, target, source.Target.VectorControl.Register, index);
            const std::uint32_t result = define(source, index, target);
            const std::uint32_t vector = lowLaneOf(source, source.Code.Operations[index].Operands[0]);
            const Operand first = vector != Demand::NoFold ? virtualOperand(target.RegisterOf[vector], Access::Read) : operandOf(source, index, 0, target);
            target.Out.copy(virtualOperand(result, Access::Write), first, index);
            if (const std::uint32_t load = target.Wanted.Loads[index]; load != Demand::NoFold)
            {
                const auto width = static_cast<std::uint8_t>(bil::bitWidth(operandType(source, index, 1)));
                const Memory memory = accessedMemory(source, load, static_cast<std::uint8_t>(width / 8), target);
                target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::ReadWrite), memoryOperand(memory, Access::Read) }, index, landingOf(target));
                return;
            }
            // The result has operand 0's value in the lane the instruction computes, as an
            // operand 1 that is that value is read: the result is both.
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::ReadWrite), secondOf(source, index, result, target) }, index);
        }

        // Whether the insert puts into a vector's lowest f32 lane an f32's sum,
        // difference, product or quotient of that lane, or of such a one of it, and so
        // on, as ADDSS XMM0 and MULSS XMM0 after it leave XMM0: expandRoundedBinary
        // computes each on a copy of its operand 0's register, the vector's first, which
        // so has the vector's other lanes: the insert is the last one's register.
        bool insertsComputedLane(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& insert = source.Code.Operations[index];
            if (!insertsLowSingle(source, index))
            {
                return false;
            }
            constexpr unsigned MaxChain = 16;
            std::uint32_t computed = insert.Operands[1];
            for (unsigned chained = 0; chained < MaxChain; chained++)
            {
                const bil::Operation& operation = source.Code.Operations[computed];
                const bool rounded = operation.Code == bil::Opcode::FAdd || operation.Code == bil::Opcode::FSub || operation.Code == bil::Opcode::FMul || operation.Code == bil::Opcode::FDiv;
                if (!rounded || !roundsSingle<2>(source, computed))
                {
                    return false;
                }
                const std::uint32_t lane = lowLaneOf(source, operation.Operands[0]);
                if (lane != Demand::NoFold)
                {
                    return lane == insert.Operands[0];
                }
                computed = operation.Operands[0];
            }
            return false;
        }

        void expandInsertComputedLane(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            target.RegisterOf[index] = target.RegisterOf[source.Code.Operations[index].Operands[1]];
        }

        // Whether it is f32 lanes' arithmetic rounded in the guest's MXCSR as it is there,
        // as roundsSingle.
        template <std::uint32_t Environment>
        bool roundsSingleLanes(const CoverSource& source, std::uint32_t index)
        {
            return isControlAt(source, source.Target.VectorControl.Register, source.Code.Operations[index].Operands[Environment], index);
        }

        template <Code Instruction>
        void expandSquareRoot(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            controlHome(source, target, source.Target.VectorControl.Register, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // The host's estimate, which no control value rounds: its vendor's in its last
        // bits, where the interpreter's handler has the console's (Form::Vendor).
        template <Code Instruction>
        void expandEstimate(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // Whether the operation is an integer's access to the guest's memory, ordered as
        // amd64 orders every access of its own: a device's order needs more.
        bool accessesGuestInteger(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return bil::isIn(operation.DataType, bil::IntegerTypeMask) && bil::orderingOf(operation.Auxiliary) != bil::Ordering::Device;
        }

        // The guest's memory an access reads or writes, at the address operand 0 is,
        // folded where Demand folded it.
        Memory accessedMemory(const CoverSource& source, std::uint32_t index, std::uint8_t size, const CoverTarget& target)
        {
            const Demand::Address& folded = target.Wanted.Addresses[index];
            if (folded.Absolute)
            {
                return absoluteMemory(static_cast<std::uint32_t>(folded.Displacement), size);
            }
            if (folded.Register != Demand::NoFold && folded.Added != Demand::NoFold)
            {
                return guestMemory(target.RegisterOf[folded.Register], folded.Scale, target.RegisterOf[folded.Added], size, folded.Displacement);
            }
            if (folded.Register != Demand::NoFold)
            {
                return guestMemory(target.RegisterOf[folded.Register], size, folded.Displacement, folded.Scale);
            }
            return guestMemory(target.RegisterOf[source.Code.Operations[index].Operands[0]], size);
        }

        // Whether it puts a loaded integer in the lowest lane of the constant zero.
        template <bil::LaneFormat Format>
        bool insertsLoadedLane(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return insertsLane<Format, 0>(source, index) && isZeroVector(source, operation.Operands[0]) && source.Code.Operations[operation.Operands[1]].Code == bil::Opcode::Load;
        }

        // The loaded integer the vector's lowest lane, the rest of it zero: by Load from the
        // load's memory where Demand folds the load in, else moved from its register.
        template <LaneMove Move, Code Load>
        void expandInsertLoadedLane(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            const std::uint32_t load = target.Wanted.Loads[index];
            if (load != Demand::NoFold)
            {
                const Memory memory = accessedMemory(source, load, static_cast<std::uint8_t>(Move.Width / 8), target);
                target.Out.host(codeOf(Load), Move.Width, { virtualOperand(result, Access::Write), memoryOperand(memory, Access::Read) }, index, landingOf(target));
                return;
            }
            target.Out.host(codeOf(Move.FromGeneral), Move.Width, { virtualOperand(result, Access::Write), operandOf(source, index, 1, target) }, index);
        }

        // mov from the guest's memory at operand 0, or movzx where the value is narrower
        // than a register write. A fault leaves by the block's landing.
        void expandLoad(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned width = bil::bitWidth(operation.DataType);
            const Memory memory = accessedMemory(source, index, static_cast<std::uint8_t>(width / 8), target);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(width < NarrowestRegisterWrite ? Code::MovZeroExtend : Code::Mov), static_cast<std::uint8_t>(width), { virtualOperand(result, Access::Write), memoryOperand(memory, Access::Read) }, index, landingOf(target));
        }

        // What a block marks the pages its stores write with: the map's register, and the
        // page shift's where SHRX takes it. The host's own, which keeps the map, and has
        // the shift in its low half, where it has one and the marks are the direct
        // translator's; else loaded at the store, or at the block's first marked store
        // where the marks are the direct translator's.
        struct MarkMap
        {
            AddressRegister Map;
            std::optional<Operand> Count;
        };

        MarkMap markMapOf(const CoverSource& source, CoverTarget& target, std::uint32_t index)
        {
            static const bool Shifts = HostFeatures::detect().BMI2;
            if (target.Marks && source.Target.MarkMap)
            {
                const HostRegister map = *source.Target.MarkMap;
                return { .Map = { .Virtual = false, .Host = map, .Number = 0 }, .Count = Shifts ? std::optional(hostOperand(map, Access::Read)) : std::nullopt };
            }
            Builder& out = target.Out;
            std::uint32_t map = target.Marks ? target.MarkRegisters[0] : NoRegister;
            std::uint32_t count = target.Marks ? target.MarkRegisters[1] : NoRegister;
            if (map == NoRegister)
            {
                map = out.add(bil::Type::I64);
                out.host(codeOf(Code::Mov), FullWidth, { virtualOperand(map, Access::Write), immediateOperand(static_cast<std::int64_t>(WriteWatch::marks())) }, index);
                if (Shifts)
                {
                    count = out.add(bil::Type::I64);
                    out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(count, Access::Write), immediateOperand(GuestWrites::PageShift) }, index);
                }
                if (target.Marks)
                {
                    target.MarkRegisters = { map, count };
                }
            }
            return { .Map = { .Virtual = true, .Host = {}, .Number = map }, .Count = count != NoRegister ? std::optional(virtualOperand(count, Access::Read)) : std::nullopt };
        }

        // The mark of a page written: the page displacement's, plus the number in the
        // register page where there is one.
        void markPage(Builder& out, const MarkMap& with, std::uint32_t page, std::int32_t displacement, std::uint32_t index)
        {
            Memory mark = hostMemory({}, displacement, 1);
            mark.Base = with.Map;
            if (page != NoRegister)
            {
                mark.Adds = true;
                mark.Added = { .Virtual = true, .Host = {}, .Number = page };
            }
            out.host(codeOf(Code::Mov), ByteWidth, { memoryOperand(mark, Access::Write), immediateOperand(GuestWrites::Written) }, index);
        }

        // Into a register of its own, the number of the page of the byte offset after the
        // address in the register address, in width bits: of 64, the byte's address in
        // 64 bits, so that the last byte of a store that runs past the guest's 4 GB has the
        // map's trailing byte, no page's; of 32, wrapping as the guest's addresses do.
        // Without the flags, which may be the guest's: LEA, and where the processor has
        // it, SHRX by the map's count.
        std::uint32_t pageOf(Builder& out, const MarkMap& with, std::uint32_t address, std::int32_t offset, std::uint8_t width, std::uint32_t index)
        {
            const std::uint32_t page = out.add(width == FullWidth ? bil::Type::I64 : bil::Type::I32);
            if (offset != 0)
            {
                out.host(codeOf(Code::AddAddressImmediate), width, { virtualOperand(page, Access::Write), virtualOperand(address, Access::Read), immediateOperand(offset) }, index);
            }
            // SHRX shifts into a register of its own: from the address itself where no
            // offset is added.
            const std::uint32_t from = offset != 0 ? page : address;
            if (with.Count)
            {
                out.host(codeOf(Code::ShiftRightBy), width, { virtualOperand(page, Access::Write), virtualOperand(from, Access::Read), *with.Count }, index);
                return page;
            }
            if (offset == 0)
            {
                out.copy(virtualOperand(page, Access::Write), virtualOperand(address, Access::Read), index);
            }
            shift(out, Code::ShiftRight, width, page, GuestWrites::PageShift, index);
            return page;
        }

        // The marks of the pages a store of size bytes at the guest address in the register
        // wrote: those of its first byte and its last.
        void markStore(const CoverSource& source, CoverTarget& target, std::uint32_t address, unsigned size, std::uint32_t index)
        {
            const MarkMap with = markMapOf(source, target, index);
            markPage(target.Out, with, pageOf(target.Out, with, address, 0, FullWidth, index), 0, index);
            if (size > 1)
            {
                markPage(target.Out, with, pageOf(target.Out, with, address, static_cast<std::int32_t>(size - 1), FullWidth, index), 0, index);
            }
        }

        // The marks of the stores that share them, after the last, Demand::Marked::Span:
        // the pages of the span's first byte and its last, from its base's register in 32
        // bits, as the direct translator's are; or at a constant address, the pages
        // themselves.
        void markSpan(const CoverSource& source, CoverTarget& target, const Demand::Marked& span, std::uint32_t index)
        {
            Builder& out = target.Out;
            const MarkMap with = markMapOf(source, target, index);
            if (span.Base == Demand::NoFold)
            {
                const std::uint64_t first = static_cast<std::uint32_t>(span.First);
                const auto firstPage = static_cast<std::int32_t>(first >> GuestWrites::PageShift);
                const auto lastPage = static_cast<std::int32_t>((first + static_cast<std::uint32_t>(span.Size) - 1) >> GuestWrites::PageShift);
                markPage(out, with, NoRegister, firstPage, index);
                if (lastPage != firstPage)
                {
                    markPage(out, with, NoRegister, lastPage, index);
                }
                return;
            }
            const std::uint32_t base = target.RegisterOf[span.Base];
            const std::uint32_t firstPage = pageOf(out, with, base, span.First, HalfWidth, index);
            const std::uint32_t lastPage = span.Size > 1 ? pageOf(out, with, base, static_cast<std::int32_t>(static_cast<std::uint32_t>(span.First) + static_cast<std::uint32_t>(span.Size) - 1), HalfWidth, index) : NoRegister;
            markPage(out, with, firstPage, 0, index);
            if (lastPage != NoRegister)
            {
                markPage(out, with, lastPage, 0, index);
            }
        }

        // After a store that marks the pages it writes, its marks: its own, none where a
        // later store makes them, or those of the stores that share them.
        void markAfter(const CoverSource& source, CoverTarget& target, std::uint32_t index, unsigned size)
        {
            const Demand::Marked& marked = target.Wanted.Marks[index];
            switch (marked.Mark)
            {
            case Demand::Marked::Kind::Own:
                markStore(source, target, target.RegisterOf[source.Code.Operations[index].Operands[0]], size, index);
                break;
            case Demand::Marked::Kind::Later:
                break;
            case Demand::Marked::Kind::Span:
                markSpan(source, target, marked, index);
                break;
            }
        }

        // Whether a store marks the pages it writes: all but those through the guest's
        // stack pointer, which is not tracked, as the direct translator has it, where
        // the block's marks are its.
        bool marks(const bil::Operation& store, const CoverTarget& target)
        {
            return leavesMarks(store, target.Marks);
        }

        // The instruction on memory of an update's operation, Demand::Updates.
        Code updateCode(bil::Opcode code)
        {
            switch (code)
            {
            case bil::Opcode::Add:
                return Code::Add;
            case bil::Opcode::Sub:
                return Code::Sub;
            case bil::Opcode::And:
                return Code::And;
            case bil::Opcode::Or:
                return Code::Or;
            default:
                return Code::Xor;
            }
        }

        // mov of operand 1 to the guest's memory at operand 0, then the marks of the pages
        // written, those of its first byte and its last, as the host's store makes them:
        // after the store, so that whoever sees a mark sees what was written. A fault
        // leaves by the block's landing, with nothing marked. Where Demand folds an update
        // in, its operation's instruction on that memory in place of the mov, which reads
        // it first, and so faults where the load would; where the flags it leaves are read,
        // Cover makes it where their flagsof is.
        void expandStore(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned width = bil::bitWidth(operation.DataType);
            const unsigned size = width / 8;
            const Memory memory = accessedMemory(source, index, static_cast<std::uint8_t>(size), target);
            const Demand::Update update = index < target.Wanted.Updates.size() ? target.Wanted.Updates[index] : Demand::Update{};
            if (update.Operation != Demand::NoFold && update.Flags != Demand::NoFold)
            {
                // The flagsof's register is the flags it leaves; an inc's or a dec's passes CF
                // of the flags before.
                const bil::Operation& flagsof = source.Code.Operations[update.Flags];
                const bil::FlagsKind kind = bil::kindOf(flagsof.Auxiliary);
                const std::uint32_t flags = target.Out.add(bil::Type::Flags);
                target.RegisterOf[update.Flags] = flags;
                if (kind == bil::FlagsKind::Increment || kind == bil::FlagsKind::Decrement)
                {
                    const Code instruction = kind == bil::FlagsKind::Increment ? Code::Increment : Code::Decrement;
                    target.Out.passing(target.RegisterOf[flagsof.Operands[1]], flags, codeOf(instruction), static_cast<std::uint8_t>(width), { memoryOperand(memory, Access::ReadWrite) }, index, landingOf(target));
                }
                else
                {
                    const Code instruction = updateCode(source.Code.Operations[update.Operation].Code);
                    target.Out.leaving(flags, codeOf(instruction), static_cast<std::uint8_t>(width), { memoryOperand(memory, Access::ReadWrite), readOf(source, update.Operation, update.Other, width, target) }, index, landingOf(target));
                }
            }
            else if (update.Operation != Demand::NoFold)
            {
                const Code instruction = updateCode(source.Code.Operations[update.Operation].Code);
                target.Out.host(codeOf(instruction), static_cast<std::uint8_t>(width), { memoryOperand(memory, Access::ReadWrite), readOf(source, update.Operation, update.Other, width, target) }, index, landingOf(target));
            }
            else
            {
                // A constant another form made a register of is that register: mov to
                // memory holds an immediate as wide as the access, and the register none.
                const std::uint32_t made = immediateAt(source, index, 1, width) ? target.RegisterOf[operation.Operands[1]] : NoRegister;
                const Operand value = target.Reuses && made != NoRegister ? virtualOperand(made, Access::Read) : readOf(source, index, 1, width, target);
                target.Out.host(codeOf(Code::Mov), static_cast<std::uint8_t>(width), { memoryOperand(memory, Access::Write), value }, index, landingOf(target));
            }
            if (marks(operation, target))
            {
                markAfter(source, target, index, size);
            }
        }

        // Whether the operation is an access of Type to the guest's memory, but a
        // device's.
        template <bil::Type Type>
        bool accessesGuest(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return operation.DataType == Type && bil::orderingOf(operation.Auxiliary) != bil::Ordering::Device;
        }

        // Instruction from the guest's memory at operand 0, to a vector register: an
        // f32's 4 bytes, which clears the rest of it, or a v128's 16.
        template <Code Instruction>
        void expandLoadVector(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned width = bil::bitWidth(operation.DataType);
            const Memory memory = accessedMemory(source, index, static_cast<std::uint8_t>(width / 8), target);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), static_cast<std::uint8_t>(width), { virtualOperand(result, Access::Write), memoryOperand(memory, Access::Read) }, index, landingOf(target));
        }

        // Instruction of the vector register operand 1 to the guest's memory at operand
        // 0, then the marks, as an integer's store.
        template <Code Instruction>
        void expandStoreVector(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned width = bil::bitWidth(operation.DataType);
            const Memory memory = accessedMemory(source, index, static_cast<std::uint8_t>(width / 8), target);
            target.Out.host(codeOf(Instruction), static_cast<std::uint8_t>(width), { memoryOperand(memory, Access::Write), operandOf(source, index, 1, target) }, index, landingOf(target));
            if (marks(operation, target))
            {
                markAfter(source, target, index, width / 8);
            }
        }

        // A store's value, a constant the mov holds.
        std::uint8_t storeImmediates(const CoverSource& source, std::uint32_t index)
        {
            return immediateAt(source, index, 1, bil::bitWidth(source.Code.Operations[index].DataType)) ? SecondImmediate : std::uint8_t{ 0 };
        }

        // Operand 1 of an instruction that computes in the type's width and holds an
        // immediate there.
        std::uint8_t binaryImmediates(const CoverSource& source, std::uint32_t index)
        {
            return immediateAt(source, index, 1, computedWidth(source.Code.Operations[index].DataType)) ? SecondImmediate : std::uint8_t{ 0 };
        }

        // Whether the value is the constant zero.
        bool isZero(const CoverSource& source, std::uint32_t value)
        {
            const bil::Operation& operation = source.Code.Operations[value];
            return operation.Code == bil::Opcode::Const && operation.Immediate == 0;
        }

        // An operation whose i1 is a condition of the flags another's instruction leaves.
        struct Fusion
        {
            bil::Opcode Code;
            Condition Holds;
        };

        // Of an add's and a sub's operands, with nothing carried or borrowed in: the
        // carry or borrow out and the overflow, as the instruction leaves them.
        constexpr Fusion AddFusionTable[] = { { bil::Opcode::AddCarry, Condition::Below }, { bil::Opcode::AddOverflow, Condition::Overflow } };
        constexpr Fusion SubFusionTable[] = { { bil::Opcode::SubBorrow, Condition::Below }, { bil::Opcode::SubOverflow, Condition::Overflow } };
        // Of a result compared with zero.
        constexpr Fusion ResultFusionTable[] = { { bil::Opcode::Equal, Condition::Equal }, { bil::Opcode::NotEqual, Condition::NotEqual } };

        constexpr std::span<const Fusion> operandFusions(Code instruction) noexcept
        {
            return instruction == Code::Add ? std::span<const Fusion>(AddFusionTable) : instruction == Code::Sub ? std::span<const Fusion>(SubFusionTable)
                                                                                                                 : std::span<const Fusion>();
        }

        // Whether the instruction leaves the zero flag as its result is: add, sub, and,
        // or and xor do, imul does not.
        constexpr bool leavesResult(Code instruction) noexcept
        {
            return instruction == Code::Add || instruction == Code::Sub || instruction == Code::And || instruction == Code::Or || instruction == Code::Xor;
        }

        // How many operations after one its flags are looked for in: the lift has an
        // instruction's flags follow its result.
        constexpr std::uint32_t FusionReach = 16;

        // The condition the operation at later is of the flags the instruction computing
        // the one at index leaves, in the bits the type has: of the same operands with
        // nothing carried in, or of the result compared with zero. An add's or a sub's
        // only where it computes in the type's own bits; the others leave no bit above
        // them. None where it is no such operation.
        std::optional<Condition> fusedWith(const CoverSource& source, std::uint32_t index, std::uint32_t later, Code instruction, unsigned width)
        {
            const bil::Operation& computed = source.Code.Operations[index];
            const bil::Operation& operation = source.Code.Operations[later];
            const bool arithmetic = instruction == Code::Add || instruction == Code::Sub;
            if (arithmetic && bil::bitWidth(computed.DataType) != width)
            {
                return std::nullopt;
            }
            for (const Fusion& fusion : operandFusions(instruction))
            {
                if (operation.Code == fusion.Code && operation.Operands[0] == computed.Operands[0] && operation.Operands[1] == computed.Operands[1] && isZero(source, operation.Operands[2]))
                {
                    return fusion.Holds;
                }
            }
            for (const Fusion& fusion : ResultFusionTable)
            {
                if (leavesResult(instruction) && operation.Code == fusion.Code && operation.Operands[0] == index && isZero(source, operation.Operands[1]))
                {
                    return fusion.Holds;
                }
            }
            return std::nullopt;
        }

        // The result becomes operand 0, then itself and operand 1 by Instruction, narrowed
        // where Carries: where the instruction may leave bits above a narrow type's.
        // Where Holds, the instruction holds an immediate, and operand 1 may be one.
        //
        // Where the block's forms fuse, the operations soon after that are conditions of
        // the flags the instruction leaves are those flags' from here: each has the flags
        // register the instruction names, and its register, where one is demanded, set by
        // a read of them right after, while they stand. Their own forms then make nothing.
        // Whether the value is the constant one.
        bool isOne(const CoverSource& source, std::uint32_t value)
        {
            const bil::Operation& operation = source.Code.Operations[value];
            return operation.Code == bil::Opcode::Const && operation.Immediate == 1;
        }

        // A flagsof soon after an operation whose instruction leaves the flags it computes,
        // in the type's own bits: its index, and the instruction that leaves them, where it
        // is inc or dec in place of add or sub of one. Those two read the flags before, a
        // register by then.
        struct FlagsFusion
        {
            std::uint32_t Later = 0;
            Code Instruction = Code::Mov;
        };

        // The flagsof the instruction computing the operation at index leaves: of its
        // kind, over the same operands or of its result, at the type's width, and made by
        // no other form yet.
        std::optional<FlagsFusion> fusedFlags(const CoverSource& source, std::uint32_t index, Code instruction, const CoverTarget& target)
        {
            const bil::Operation& computed = source.Code.Operations[index];
            const auto count = static_cast<std::uint32_t>(source.Code.Operations.size());
            for (std::uint32_t later = index + 1; later < count && later - index <= FusionReach; later++)
            {
                const bil::Operation& operation = source.Code.Operations[later];
                if (operation.Code != bil::Opcode::FlagsOf || bil::widthOf(operation.Auxiliary) != computed.DataType || target.RegisterOf[later] != NoRegister)
                {
                    continue;
                }
                const bil::FlagsKind kind = bil::kindOf(operation.Auxiliary);
                const bool operands = operation.Operands[0] == computed.Operands[0] && operation.Operands[1] == computed.Operands[1];
                const bool logic = instruction == Code::And || instruction == Code::Or || instruction == Code::Xor;
                if ((instruction == Code::Add && kind == bil::FlagsKind::Add && operands) || (instruction == Code::Sub && kind == bil::FlagsKind::Sub && operands) || (logic && kind == bil::FlagsKind::Logic && operation.Operands[0] == index) || (instruction == Code::Neg && kind == bil::FlagsKind::Negate && operation.Operands[0] == computed.Operands[0]))
                {
                    return FlagsFusion{ .Later = later, .Instruction = instruction };
                }
                const bool stepped = (instruction == Code::Add && kind == bil::FlagsKind::Increment) || (instruction == Code::Sub && kind == bil::FlagsKind::Decrement);
                if (stepped && operation.Operands[0] == computed.Operands[0] && isOne(source, computed.Operands[1]) && target.RegisterOf[operation.Operands[1]] != NoRegister)
                {
                    return FlagsFusion{ .Later = later, .Instruction = instruction == Code::Add ? Code::Increment : Code::Decrement };
                }
            }
            return std::nullopt;
        }

        // The flags register the instruction of the operation at index leaves the guest's
        // flags of the fused flagsof in: the flagsof's register from here.
        std::uint32_t fusedRegister(const FlagsFusion& fused, CoverTarget& target)
        {
            const std::uint32_t flags = target.Out.add(bil::Type::Flags);
            target.RegisterOf[fused.Later] = flags;
            return flags;
        }

        // The result becomes operand 0, then itself and operand 1 by Instruction, narrowed
        // where Carries: where the instruction may leave bits above a narrow type's.
        // Where Holds, the instruction holds an immediate, and operand 1 may be one.
        //
        // Where the block's forms fuse, the operations soon after that are conditions of
        // the flags the instruction leaves are those flags' from here: each has the flags
        // register the instruction names, and its register, where one is demanded, set by
        // a read of them right after, while they stand. Their own forms then make nothing.
        // Whether LEA computes Instruction of the operands in width's bits: an add of two
        // registers, or an add or a sub of a register and an immediate its displacement
        // holds, negated for a sub.
        // Whether an operation after the one at index other than except reads its value.
        bool readElsewhere(const CoverSource& source, std::uint32_t index, std::uint32_t except)
        {
            for (std::uint32_t later = index + 1; later < source.Code.Operations.size(); later++)
            {
                const bil::Operation& user = source.Code.Operations[later];
                const std::uint32_t operands = bil::operandCount(user);
                for (std::uint32_t operand = 0; later != except && operand < operands; operand++)
                {
                    if (user.Operands[operand] == index)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        template <Code Instruction>
        bool addsAddress(const Operand& first, const Operand& second, std::uint8_t width)
        {
            if ((Instruction != Code::Add && Instruction != Code::Sub) || first.Kind != OperandKind::Virtual || (width != HalfWidth && width != FullWidth))
            {
                return false;
            }
            if (second.Kind == OperandKind::Virtual)
            {
                return Instruction == Code::Add;
            }
            if (second.Kind != OperandKind::Immediate)
            {
                return false;
            }
            // Of 32 bits, any: the displacement is the immediate modulo 2^32.
            const std::int64_t added = Instruction == Code::Sub ? -second.Immediate : second.Immediate;
            return width == HalfWidth || (added >= INT32_MIN && added <= INT32_MAX);
        }

        // A flagsof of the guest's flags the instruction leaves is that register, the
        // instruction made in the type's own bits: of values zero-extended, it leaves none
        // above them. Of an add or a sub of one, the flagsof an inc's or a dec's, which
        // keep CF from the flags before: inc or dec, which keeps it from the host's, the
        // flags before restored where they no longer stand.
        template <Code Instruction, bool Carries, bool Holds>
        void expandBinary(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            // Where Demand folded the constants under operand 0, the value they are added to,
            // and their sum: LEA's base and displacement. Where it folded the whole sum, LEA
            // of it, which leaves no flags: nothing takes those of it.
            const Demand::Address& folded = target.Wanted.Addresses[index];
            if (folded.Sum)
            {
                const std::int64_t packed = static_cast<std::int64_t>((std::uint64_t{ folded.Scale } << 32) | static_cast<std::uint32_t>(folded.Displacement));
                target.Out.host(codeOf(Code::IndexAddress), HalfWidth, { virtualOperand(result, Access::Write), virtualOperand(target.RegisterOf[folded.Added], Access::Read), virtualOperand(target.RegisterOf[folded.Register], Access::Read), immediateOperand(packed) }, index);
                return;
            }
            const bool offset = folded.Register != Demand::NoFold;
            const Operand first = offset ? virtualOperand(target.RegisterOf[folded.Register], Access::Read) : operandOf(source, index, 0, target);
            const std::optional<FlagsFusion> fused = target.Fuses ? fusedFlags(source, index, Instruction, target) : std::nullopt;
            // An operand read in place of its low bits has others above them: the
            // instruction is of the type's own bits, and a result read narrowed after.
            const bool narrowed = narrowedAt(index, target);
            const auto width = static_cast<std::uint8_t>(fused || narrowed ? bil::bitWidth(type) : computedWidth(type));
            // Operand 1 loaded by the same guest instruction: its memory, which the
            // instruction faults at as the load would.
            const std::optional<Operand> loaded = foldedLoad(source, index, width, target);
            const std::uint32_t landing = loaded ? landingOf(target) : NoLabel;
            const auto read = [&]
            {
                return Holds ? readOf(source, index, 1, width, target) : operandOf(source, index, 1, target);
            };
            const Operand second = loaded ? *loaded : read();
            const bool stepped = fused && fused->Instruction != Instruction;
            std::array<std::pair<std::uint32_t, Condition>, FusionReach> conditions{};
            std::uint32_t conditionCount = 0;
            const auto count = static_cast<std::uint32_t>(source.Code.Operations.size());
            for (std::uint32_t later = index + 1; target.Fuses && later < count && later - index <= FusionReach; later++)
            {
                // None of inc's and dec's, whose CF is the guest's flags' before.
                const std::optional<Condition> holds = fusedWith(source, index, later, stepped ? Code::Mov : Instruction, width);
                if (holds)
                {
                    conditions[conditionCount++] = { later, *holds };
                }
            }
            // A sum or a difference whose flags nothing reads leaves the host's, which may
            // be the guest's: LEA, into the result's own register.
            // A register added to the value the constants are folded under: LEA of the two
            // and the constants' sum, of 32 bits; of others, as an add.
            const bool displaced = offset && folded.Displacement != 0 && second.Kind != OperandKind::Immediate;
            if (!fused && conditionCount == 0 && displaced && width == HalfWidth && addsAddress<Instruction>(first, second, width))
            {
                target.Out.host(codeOf(Code::IndexAddress), HalfWidth, { virtualOperand(result, Access::Write), first, second, immediateOperand(static_cast<std::uint32_t>(folded.Displacement)) }, index);
                if (Carries)
                {
                    narrow(target.Out, result, type, index);
                }
                return;
            }
            if (!fused && conditionCount == 0 && !displaced && addsAddress<Instruction>(first, second, width))
            {
                const bool immediate = second.Kind == OperandKind::Immediate;
                const std::int64_t added = (Instruction == Code::Sub ? -second.Immediate : second.Immediate) + (offset ? folded.Displacement : 0);
                const Operand addend = immediate ? immediateOperand(width == FullWidth ? added : static_cast<std::int32_t>(static_cast<std::uint32_t>(added))) : second;
                target.Out.host(codeOf(immediate ? Code::AddAddressImmediate : Code::AddAddress), width, { virtualOperand(result, Access::Write), first, addend }, index);
                if (Carries)
                {
                    narrow(target.Out, result, type, index);
                }
                return;
            }
            // An and whose value only the flags of it are read of: test, which writes no
            // register.
            const bool tests = Instruction == Code::And && fused && !stepped && !offset && !readElsewhere(source, index, fused->Later);
            // A value with itself is the result with itself, its copy: the value is read
            // no more where nothing after reads it, and the result may be where it is, as
            // XOR EAX, EAX. Xored with or less itself, it is zero whatever it is: the
            // result alone, cleared, with the flags a subtraction leaves too.
            const bool itself = !offset && !tests && first.Kind == OperandKind::Virtual && second.Kind == OperandKind::Virtual && first.Virtual == second.Virtual;
            const bool zeroes = itself && !stepped && (Instruction == Code::Xor || Instruction == Code::Sub);
            const Operand other = itself ? virtualOperand(result, Access::Read) : second;
            if (offset && folded.Displacement != 0)
            {
                target.Out.host(codeOf(Code::AddAddressImmediate), HalfWidth, { virtualOperand(result, Access::Write), first, immediateOperand(folded.Displacement) }, index);
            }
            else if (!tests && !zeroes)
            {
                target.Out.copy(virtualOperand(result, Access::Write), first, index);
            }
            std::uint32_t flags = fused ? fusedRegister(*fused, target) : NoRegister;
            if (flags == NoRegister && conditionCount != 0)
            {
                flags = target.Out.flags();
            }
            if (stepped)
            {
                const std::uint32_t before = target.RegisterOf[source.Code.Operations[fused->Later].Operands[1]];
                target.Out.passing(before, flags, codeOf(fused->Instruction), width, { virtualOperand(result, Access::ReadWrite) }, index);
            }
            else if (tests)
            {
                // Memory is test's first operand, of the two it reads alike.
                target.Out.leaving(flags, codeOf(Code::Test), width, { loaded ? second : first, loaded ? first : second }, index, landing);
            }
            else if (zeroes && flags != NoRegister)
            {
                target.Out.leaving(flags, codeOf(Code::Zero), HalfWidth, { virtualOperand(result, Access::Write) }, index);
            }
            else if (zeroes)
            {
                target.Out.host(codeOf(Code::Zero), HalfWidth, { virtualOperand(result, Access::Write) }, index);
            }
            else if (flags != NoRegister)
            {
                target.Out.leaving(flags, codeOf(Instruction), width, { virtualOperand(result, Access::ReadWrite), other }, index, landing);
            }
            else
            {
                target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::ReadWrite), other }, index, landing);
            }
            for (std::uint32_t i = 0; i < conditionCount; i++)
            {
                const auto [later, holds] = conditions[i];
                target.ConditionOf[later] = { .Flags = flags, .Condition = conditionOf(holds) };
                if (target.Wanted.Registered[later])
                {
                    const std::uint32_t made = define(source, later, target);
                    target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(made, Access::Write), immediateOperand(0) }, later);
                    target.Out.conditional(codeOf(Code::Set), conditionOf(holds), ByteWidth, { virtualOperand(made, Access::ReadWrite) }, later, flags);
                    target.Out.truth(flags, conditionOf(holds), made);
                }
            }
            const bool above = narrowed && !tests && target.Wanted.Registered[index];
            if (((Carries && !fused) || above) && !zeroes)
            {
                narrow(target.Out, result, type, index);
            }
        }

        // Where the block's forms fuse, a flagsof of a negation of the same value is the
        // flags neg leaves, made in the type's own bits.
        template <Code Instruction>
        void expandUnary(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            const std::optional<FlagsFusion> fused = target.Fuses && Instruction == Code::Neg ? fusedFlags(source, index, Instruction, target) : std::nullopt;
            if (fused)
            {
                target.Out.leaving(fusedRegister(*fused, target), codeOf(Instruction), static_cast<std::uint8_t>(bil::bitWidth(type)), { virtualOperand(result, Access::ReadWrite) }, index);
                return;
            }
            target.Out.host(codeOf(Instruction), computedWidth(type), { virtualOperand(result, Access::ReadWrite) }, index);
            narrow(target.Out, result, type, index);
        }

        // Whether the processor counts set bits, of an integer: without, the handler does.
        bool countsSet(const CoverSource& source, std::uint32_t index)
        {
            static const bool Counts = HostFeatures::detect().POPCNT;
            return Counts && computes<bil::IntegerTypeMask>(source, index);
        }

        // popcnt, of the 32 bits or the 64 the value is held in, zero above its own. The
        // count fits the value's type.
        void expandCountSet(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::CountSet), computedWidth(type), { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // Whether the processor counts leading zeros, of an i32 or i64: without, and of
        // narrower types, the handler does.
        bool countsLeadingZeros(const CoverSource& source, std::uint32_t index)
        {
            static const bool Counts = HostFeatures::detect().LZCNT;
            return Counts && computes<bil::maskOf(bil::Type::I32) | bil::maskOf(bil::Type::I64)>(source, index);
        }

        // lzcnt, of the value's own width, which is the count's for zero as bIL has it.
        void expandCountLeadingZeros(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::CountLeadingZeros), computedWidth(type), { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // Memory's 80-bit format, docs/x87.md "The m80 edge": each form computes the common
        // values in line, then tests whether the value is one, and goes on at done where it
        // is. The rest falls into the operation's handler, which leaves its result where the
        // form's is; guest state is then brought back where the form had it, so that both
        // ways meet holding the same.
        void handleRest(const CoverSource& source, std::uint32_t index, CoverTarget& target, std::uint32_t result, std::uint32_t done)
        {
            const Residence before = target.Held;
            GenericForm.Expand(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(target.RegisterOf[index], Access::Read), index);
            target.RegisterOf[index] = result;
            for (std::size_t part = 0; part < source.Target.Homes.size(); part++)
            {
                if (before.Home[part] && !target.Held.Home[part])
                {
                    bring(target.Out, source.Target, target.Edge, target.Held, part, Location::Home, index);
                }
            }
            target.Held = before;
            target.Out.bind(done);
        }

        // A general register of the f64 operand's bits.
        std::uint32_t bitsOf(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t bits = target.Out.add(bil::Type::I64);
            target.Out.host(codeOf(Code::MoveToGeneralFull), FullWidth, { virtualOperand(bits, Access::Write), operandOf(source, index, 0, target) }, index);
            return bits;
        }

        // A copy of operand, to compute in.
        std::uint32_t copied(CoverTarget& target, Operand operand, std::uint32_t index)
        {
            const std::uint32_t copy = target.Out.add(bil::Type::I64);
            target.Out.copy(virtualOperand(copy, Access::Write), operand, index);
            return copy;
        }

        // Of a register, by an immediate: a comparison reads it, the rest change it.
        void byImmediate(CoverTarget& target, Code code, std::uint8_t width, std::uint32_t value, std::int64_t immediate, std::uint32_t index)
        {
            const Access access = code == Code::Compare ? Access::Read : Access::ReadWrite;
            target.Out.host(codeOf(code), width, { virtualOperand(value, access), immediateOperand(immediate) }, index);
        }

        // Whether it rounds to nearest, as the lifter's initial control word has it: the
        // form's in-line rounding is that one.
        bool convertsFromExtended(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& control = source.Code.Operations[source.Code.Operations[index].Operands[2]];
            return control.Code == bil::Opcode::Const && ((control.Immediate >> 10) & 3) == 0;
        }

        bool convertsToExtended(const CoverSource&, std::uint32_t)
        {
            return true;
        }

        // Whether the processor counts leading zeros and shifts by a register: the rest of
        // f64's values are then in line too.
        bool convertsAllToExtended(const CoverSource&, std::uint32_t)
        {
            static const HostFeatures Features = HostFeatures::detect();
            return Features.LZCNT && Features.BMI2;
        }

        // An f80 whose integer bit is set and whose exponent, less 15361, is at most 2045:
        // f64's normal range. Its fraction is the significand's bits 62 to 11, the
        // exponent rebiased, and one more where bits 10 to 0 are past the half or at it
        // with bit 11 set, which carries into the exponent, to the infinity at the top.
        void expandFromExtended(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const Operand significand = operandOf(source, index, 0, target);
            const Operand top = operandOf(source, index, 1, target);
            const std::uint32_t exponent = copied(target, top, index);
            byImmediate(target, Code::And, HalfWidth, exponent, 0x7FFF, index);
            byImmediate(target, Code::Sub, HalfWidth, exponent, 15361, index);
            const std::uint32_t kept = copied(target, significand, index);
            byImmediate(target, Code::ShiftRight, FullWidth, kept, 11, index);
            const std::uint32_t rounding = copied(target, virtualOperand(kept, Access::Read), index);
            byImmediate(target, Code::And, HalfWidth, rounding, 1, index);
            const std::uint32_t low = copied(target, significand, index);
            byImmediate(target, Code::And, HalfWidth, low, 0x7FF, index);
            target.Out.host(codeOf(Code::Add), FullWidth, { virtualOperand(low, Access::ReadWrite), virtualOperand(rounding, Access::Read) }, index);
            byImmediate(target, Code::Add, FullWidth, low, 0x3FF, index);
            byImmediate(target, Code::ShiftRight, FullWidth, low, 11, index);
            // The exponent's field, the integer bit at 52 adding the one it lacks.
            const std::uint32_t bits = copied(target, virtualOperand(exponent, Access::Read), index);
            byImmediate(target, Code::ShiftLeft, FullWidth, bits, 52, index);
            target.Out.host(codeOf(Code::Add), FullWidth, { virtualOperand(bits, Access::ReadWrite), virtualOperand(kept, Access::Read) }, index);
            target.Out.host(codeOf(Code::Add), FullWidth, { virtualOperand(bits, Access::ReadWrite), virtualOperand(low, Access::Read) }, index);
            const std::uint32_t sign = copied(target, top, index);
            byImmediate(target, Code::And, HalfWidth, sign, 0x8000, index);
            byImmediate(target, Code::ShiftLeft, FullWidth, sign, 48, index);
            target.Out.host(codeOf(Code::Or), FullWidth, { virtualOperand(bits, Access::ReadWrite), virtualOperand(sign, Access::Read) }, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::MoveFromGeneralFull), FullWidth, { virtualOperand(result, Access::Write), virtualOperand(bits, Access::Read) }, index);
            // Out of the range where the integer bit is clear.
            const std::uint32_t integer = copied(target, significand, index);
            byImmediate(target, Code::ShiftRight, FullWidth, integer, 63, index);
            byImmediate(target, Code::Xor, HalfWidth, integer, 1, index);
            byImmediate(target, Code::ShiftLeft, HalfWidth, integer, 12, index);
            target.Out.host(codeOf(Code::Or), HalfWidth, { virtualOperand(exponent, Access::ReadWrite), virtualOperand(integer, Access::Read) }, index);
            const std::uint32_t done = target.Out.label();
            byImmediate(target, Code::Compare, HalfWidth, exponent, 2045, index);
            target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::BelowEqual), NoWidth, { labelOperand(done) }, index, NoRegister);
            handleRest(source, index, target, result, done);
        }

        // A normal f64's: its fraction shifted left 11 with the integer bit set, and its
        // sign over its exponent rebiased by 15360. Every f64 is an f80 exactly, so the
        // rest need no rounding: with All they are in line too, and otherwise the handler's.
        // An infinity or a NaN has the same significand, a NaN's made quiet, and an
        // exponent of all ones. A
        // zero's and a denormal's significand is the fraction shifted left 11 and then by
        // its leading zeros, and the exponent 15361 less those: a zero has 64 of them, and
        // shlx shifts by the count modulo 64, which leaves it zero, and its exponent zero.
        template <bool All>
        void expandToExtended(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t bits = bitsOf(source, index, target);
            const std::uint32_t field = copied(target, virtualOperand(bits, Access::Read), index);
            byImmediate(target, Code::ShiftRight, FullWidth, field, 52, index);
            const std::uint32_t exponent = copied(target, virtualOperand(field, Access::Read), index);
            byImmediate(target, Code::And, HalfWidth, exponent, 0x7FF, index);
            const std::uint32_t result = define(source, index, target);
            if (source.Code.Operations[index].Code == bil::Opcode::ToExtendedLow)
            {
                target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(bits, Access::Read), index);
                byImmediate(target, Code::ShiftLeft, FullWidth, result, 11, index);
                const std::uint32_t integer = target.Out.add(bil::Type::I64);
                target.Out.host(codeOf(Code::Mov), FullWidth, { virtualOperand(integer, Access::Write), immediateOperand(std::numeric_limits<std::int64_t>::min()) }, index);
                target.Out.host(codeOf(Code::Or), FullWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(integer, Access::Read) }, index);
            }
            else
            {
                target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(exponent, Access::Read), index);
                byImmediate(target, Code::Add, HalfWidth, result, 15360, index);
                byImmediate(target, Code::And, HalfWidth, field, 0x800, index);
                byImmediate(target, Code::ShiftLeft, HalfWidth, field, 4, index);
                target.Out.host(codeOf(Code::Or), HalfWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(field, Access::Read) }, index);
            }
            // Normal: an exponent of 1 to 2046.
            const std::uint32_t done = target.Out.label();
            byImmediate(target, Code::Sub, HalfWidth, exponent, 1, index);
            byImmediate(target, Code::Compare, HalfWidth, exponent, 2045, index);
            target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::BelowEqual), NoWidth, { labelOperand(done) }, index, NoRegister);
            if constexpr (!All)
            {
                handleRest(source, index, target, result, done);
                return;
            }
            const bool low = source.Code.Operations[index].Code == bil::Opcode::ToExtendedLow;
            if (low)
            {
                // A NaN's, made quiet as the x87 holds it: bit 62 set where the fraction is
                // not zero. A denormal's is made again below.
                const std::uint32_t quiet = target.Out.add(bil::Type::I64);
                target.Out.host(codeOf(Code::Mov), FullWidth, { virtualOperand(quiet, Access::Write), immediateOperand(std::int64_t{ 1 } << 62) }, index);
                target.Out.host(codeOf(Code::Or), FullWidth, { virtualOperand(quiet, Access::ReadWrite), virtualOperand(result, Access::Read) }, index);
                const std::uint32_t nonzero = copied(target, virtualOperand(bits, Access::Read), index);
                byImmediate(target, Code::ShiftLeft, FullWidth, nonzero, 12, index);
                target.Out.host(codeOf(Code::Test), FullWidth, { virtualOperand(nonzero, Access::Read), virtualOperand(nonzero, Access::Read) }, index);
                target.Out.conditional(codeOf(Code::MoveIf), conditionOf(Condition::NotEqual), FullWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(quiet, Access::Read) }, index, NoRegister);
            }
            else
            {
                // An infinity's or a NaN's: all ones over the sign.
                byImmediate(target, Code::Or, HalfWidth, result, 0x7FFF, index);
            }
            // The exponent, less 1, is 2046 for those.
            byImmediate(target, Code::Compare, HalfWidth, exponent, 2046, index);
            target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::Equal), NoWidth, { labelOperand(done) }, index, NoRegister);
            const std::uint32_t fraction = copied(target, virtualOperand(bits, Access::Read), index);
            byImmediate(target, Code::ShiftLeft, FullWidth, fraction, 11, index);
            const std::uint32_t zeros = target.Out.add(bil::Type::I64);
            target.Out.host(codeOf(Code::CountLeadingZeros), FullWidth, { virtualOperand(zeros, Access::Write), virtualOperand(fraction, Access::Read) }, index);
            if (low)
            {
                target.Out.host(codeOf(Code::ShiftLeftBy), FullWidth, { virtualOperand(result, Access::Write), virtualOperand(fraction, Access::Read), virtualOperand(zeros, Access::Read) }, index);
            }
            else
            {
                // The sign alone, a zero's; and over 15361 less the zeros, a denormal's.
                target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(field, Access::Read), index);
                target.Out.host(codeOf(Code::Test), FullWidth, { virtualOperand(fraction, Access::Read), virtualOperand(fraction, Access::Read) }, index);
                target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::Equal), NoWidth, { labelOperand(done) }, index, NoRegister);
                target.Out.host(codeOf(Code::Neg), HalfWidth, { virtualOperand(zeros, Access::ReadWrite) }, index);
                byImmediate(target, Code::Add, HalfWidth, zeros, 15361, index);
                target.Out.host(codeOf(Code::Or), HalfWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(zeros, Access::Read) }, index);
            }
            target.Out.bind(done);
        }

        // An i1's complement: its one bit, flipped. Of a value the flags are in, it is in
        // the same flags, by the opposite condition.
        void expandNotBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (const FlagRead held = heldOf(source, index, 0, target); held.Flags != NoRegister)
            {
                // A register of it, where one is demanded, is set by a read of the flags.
                const FlagRead clear = clearOf(held);
                target.ConditionOf[index] = clear;
                if (target.Wanted.Registered[index])
                {
                    const std::uint32_t made = define(source, index, target);
                    target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(made, Access::Write), immediateOperand(0) }, index);
                    target.Out.conditional(codeOf(Code::Set), clear.Condition, ByteWidth, { virtualOperand(made, Access::ReadWrite) }, index, clear.Flags);
                }
                return;
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::Xor), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(1) }, index);
        }

        // An i1 slot's byte, zero-extended, its bit moved to bit 0 and the others dropped.
        void expandGetStateBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const std::uint32_t result = define(source, index, target);
            const Memory home = homeOf(source, slot, target, false, index);
            target.Out.host(codeOf(Code::MovZeroExtend), ByteWidth, { virtualOperand(result, Access::Write), memoryOperand(home, Access::Read) }, index);
            if (slot.Home.Bit != 0)
            {
                target.Out.host(codeOf(Code::ShiftRight), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(slot.Home.Bit) }, index);
            }
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(1) }, index);
        }

        // The bit of a flags image, Host::ImageFlags, at bit, in a register of its own as
        // an i1's value.
        std::uint32_t imageBit(CoverTarget& target, std::uint32_t image, std::uint8_t bit, std::uint32_t index)
        {
            const std::uint32_t taken = target.Out.add(bil::Type::I32);
            target.Out.copy(virtualOperand(taken, Access::Write), virtualOperand(image, Access::Read), index);
            if (bit != 0)
            {
                target.Out.host(codeOf(Code::ShiftRight), HalfWidth, { virtualOperand(taken, Access::ReadWrite), immediateOperand(bit) }, index);
            }
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(taken, Access::ReadWrite), immediateOperand(1) }, index);
            return taken;
        }

        // Of Form::ImmediatesRead: an i1 slot's constant value, which is no register.
        std::uint8_t bitImmediates(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Operations[source.Code.Operations[index].Operands[0]].Code == bil::Opcode::Const ? FirstOperand : 0;
        }

        // An i1 slot's bit cleared in its byte, then set from the value, which is moved to
        // the bit's place in a register of its own: a constant one or'd as it is, and a
        // bit of a flags image, Demand::ImageRead, taken from the image.
        void expandSetStateBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const bil::Operation& value = source.Code.Operations[source.Code.Operations[index].Operands[0]];
            const bool constant = target.Immediates && value.Code == bil::Opcode::Const;
            const std::uint32_t imaged = target.Wanted.ImageRead[index];
            StateBit written{ .Offset = slot.Home.Offset, .Bit = static_cast<std::uint8_t>(slot.Home.Bit), .Value = NoRegister, .Image = NoRegister, .ImageBit = 0, .Constant = constant && value.Immediate != 0 };
            if (imaged != Demand::NoFold)
            {
                written.Image = imageFlags(source, target, imaged, index);
                written.ImageBit = static_cast<std::uint8_t>(value.Immediate + source.Target.ImageShift);
            }
            else if (!constant)
            {
                written.Value = target.RegisterOf[source.Code.Operations[index].Operands[0]];
            }
            // With the byte's other bits, where the contract has them written at once.
            if (deferBit(source, target, written))
            {
                return;
            }
            const Memory home = homeOf(source, slot, target, true, index);
            const std::int64_t others = 0xFF & ~(1 << slot.Home.Bit);
            target.Out.host(codeOf(Code::And), ByteWidth, { memoryOperand(home, Access::ReadWrite), immediateOperand(others) }, index);
            if (constant)
            {
                if (written.Constant)
                {
                    target.Out.host(codeOf(Code::Or), ByteWidth, { memoryOperand(home, Access::ReadWrite), immediateOperand(std::int64_t{ 1 } << slot.Home.Bit) }, index);
                }
                return;
            }
            Operand bit = imaged != Demand::NoFold ? virtualOperand(imageBit(target, written.Image, written.ImageBit, index), Access::Read) : operandOf(source, index, 0, target);
            if (slot.Home.Bit != 0)
            {
                const std::uint32_t placed = target.Out.add(bil::Type::I8);
                target.Out.copy(virtualOperand(placed, Access::Write), bit, index);
                target.Out.host(codeOf(Code::ShiftLeft), HalfWidth, { virtualOperand(placed, Access::ReadWrite), immediateOperand(slot.Home.Bit) }, index);
                bit = virtualOperand(placed, Access::Read);
            }
            target.Out.host(codeOf(Code::Or), ByteWidth, { memoryOperand(home, Access::ReadWrite), bit }, index);
        }

        // The register of a condition's value, zeroed before the instruction that leaves
        // the condition, by a mov, which leaves the flags: where the value is demanded in
        // one. Else none.
        std::uint32_t zeroed(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (!target.Wanted.Registered[index])
            {
                return NoRegister;
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(result, Access::Write), immediateOperand(0) }, index);
            return result;
        }

        // The zeroed register's low byte set where the flags the instruction before left
        // say holds, which makes it the truth of that; nothing with no register.
        void setWhere(CoverTarget& target, std::uint32_t flags, Condition holds, std::uint32_t result, std::uint32_t index)
        {
            if (result == NoRegister)
            {
                return;
            }
            target.Out.conditional(codeOf(Code::Set), conditionOf(holds), ByteWidth, { virtualOperand(result, Access::ReadWrite) }, index);
            target.Out.truth(flags, conditionOf(holds), result);
        }

        // An i1 slot's bit tested in its byte: its value is the condition NotEqual of the
        // flags the test leaves, and in a register, where one is demanded, set from them.
        void expandTestStateBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const Memory home = homeOf(source, slot, target, false, index);
            const std::uint32_t flags = target.Out.flags();
            const std::uint32_t result = zeroed(source, index, target);
            target.Out.leaving(flags, codeOf(Code::Test), ByteWidth, { memoryOperand(home, Access::Read), immediateOperand(std::int64_t{ 1 } << slot.Home.Bit) }, index);
            setWhere(target, flags, Condition::NotEqual, result, index);
            target.ConditionOf[index] = { .Flags = flags, .Condition = conditionOf(Condition::NotEqual) };
        }

        // The result zeroed where one is demanded, the operands compared in their type's own bits, and the
        // result's low byte set where Holds says so of them. The zero is a mov's, before
        // the comparison: it leaves the flags.
        // The bits a comparison is made in: its operands' own, an i1's a byte.
        std::uint8_t comparedWidth(const CoverSource& source, std::uint32_t index)
        {
            return static_cast<std::uint8_t>(std::max<unsigned>(bil::bitWidth(operandType(source, index, 0)), ByteWidth));
        }

        // What a value is compared with, a constant cmp holds.
        std::uint8_t compareImmediates(const CoverSource& source, std::uint32_t index)
        {
            return immediateAt(source, index, 1, comparedWidth(source, index)) ? SecondImmediate : std::uint8_t{ 0 };
        }

        template <Condition Holds>
        void expandCompare(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            // The flags of the instruction that computed what is compared with zero.
            if (target.ConditionOf[index].Flags != NoRegister)
            {
                return;
            }
            const std::uint8_t width = comparedWidth(source, index);
            const std::uint32_t flags = target.Out.flags();
            const std::uint32_t result = zeroed(source, index, target);
            const std::optional<Operand> loaded = foldedLoad(source, index, width, target);
            target.Out.leaving(flags, codeOf(Code::Compare), width, { operandOf(source, index, 0, target), loaded ? *loaded : readOf(source, index, 1, width, target) }, index, loaded ? landingOf(target) : NoLabel);
            setWhere(target, flags, Holds, result, index);
            target.ConditionOf[index] = { .Flags = flags, .Condition = conditionOf(Holds) };
        }

        // Whether the carry or borrow in, operand 2, is the constant zero: none.
        bool carriesNone(const CoverSource& source, std::uint32_t index)
        {
            return isZero(source, source.Code.Operations[index].Operands[2]);
        }

        // Of ImmediatesRead: operand 2.
        constexpr std::uint8_t ThirdImmediate = 1u << 2;

        // What is added or subtracted, a constant the instruction holds; and a carry in
        // that is none, which no instruction reads.
        std::uint8_t carriedImmediates(const CoverSource& source, std::uint32_t index)
        {
            const std::uint8_t second = immediateAt(source, index, 1, bil::bitWidth(operandType(source, index, 0))) ? SecondImmediate : std::uint8_t{ 0 };
            return static_cast<std::uint8_t>(second | (carriesNone(source, index) ? ThirdImmediate : 0));
        }

        // The carry or borrow in made the host's, the sum or difference with it made in the
        // type's own bits, in a register of its own, and the result's low byte set where
        // Holds says so of it: the carry or borrow out, Below, or the overflow. With none
        // in, where the block's forms take constants as immediates: Plain, the instruction
        // without one, which leaves the same flags; and where that only compares, of the
        // operands themselves, in no register.
        template <Code Instruction, Code Plain, Condition Holds>
        void expandCarried(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            // The flags of the instruction that added or subtracted the same.
            if (target.ConditionOf[index].Flags != NoRegister)
            {
                return;
            }
            const bil::Type type = operandType(source, index, 0);
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(type));
            const std::uint32_t flags = target.Out.flags();
            const std::uint32_t result = zeroed(source, index, target);
            const bool none = target.Immediates && carriesNone(source, index);
            if (none && Plain == Code::Compare)
            {
                target.Out.leaving(flags, codeOf(Plain), width, { operandOf(source, index, 0, target), readOf(source, index, 1, width, target) }, index);
            }
            else
            {
                const std::uint32_t computed = target.Out.add(type);
                target.Out.copy(virtualOperand(computed, Access::Write), operandOf(source, index, 0, target), index);
                if (!none)
                {
                    target.Out.host(codeOf(Code::BitTest), HalfWidth, { operandOf(source, index, 2, target), immediateOperand(0) }, index);
                }
                target.Out.leaving(flags, codeOf(none ? Plain : Instruction), width, { virtualOperand(computed, Access::ReadWrite), readOf(source, index, 1, width, target) }, index);
            }
            setWhere(target, flags, Holds, result, index);
            target.ConditionOf[index] = { .Flags = flags, .Condition = conditionOf(Holds) };
        }

        // The result becomes operand 2, then operand 1 where the condition is set: where
        // the flags it is in say so, or with it in none, where a test of it does.
        void expandSelect(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 2, target), index);
            FlagRead held = heldOf(source, index, 0, target);
            if (held.Flags == NoRegister)
            {
                const Operand condition = operandOf(source, index, 0, target);
                target.Out.host(codeOf(Code::Test), HalfWidth, { condition, condition }, index);
                held.Condition = conditionOf(Condition::NotEqual);
            }
            target.Out.conditional(codeOf(Code::MoveIf), held.Condition, computedWidth(type), { virtualOperand(result, Access::ReadWrite), operandOf(source, index, 1, target) }, index, held.Flags);
        }

        // Whether the operation's slot is the guest's status flags.
        bool accessesStatus(const CoverSource& source, std::uint32_t index)
        {
            return slotOf(source, index).DataType == bil::Type::Flags;
        }

        // The flags register that is the status flags: none, where the block has one.
        void expandGetStatus(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            target.RegisterOf[index] = statusFlags(source, target, index);
        }

        // The value's flags register is the status flags from here: nothing is written.
        // Unspecified, no register is them, and the block leaves the flags as they are.
        void expandSetStatus(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t value = source.Code.Operations[index].Operands[0];
            if (source.Code.Operations[value].Code == bil::Opcode::Unspecified)
            {
                unspecifyStatus(target);
                return;
            }
            setStatus(target, target.RegisterOf[value]);
        }

        bool unspecifiesFlags(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Operations[index].DataType == bil::Type::Flags;
        }

        // Nothing: what reads it takes the flags as they are, StatusHeld::Unspecified.
        void expandUnspecified(const CoverSource&, std::uint32_t, CoverTarget&)
        {
        }

        template <bil::FlagsKind Kind>
        bool computesFlags(const CoverSource& source, std::uint32_t index)
        {
            return bil::kindOf(source.Code.Operations[index].Auxiliary) == Kind;
        }

        // The bits a flagsof's operation is of.
        std::uint8_t flagsWidth(const CoverSource& source, std::uint32_t index)
        {
            return static_cast<std::uint8_t>(bil::bitWidth(bil::widthOf(source.Code.Operations[index].Auxiliary)));
        }

        // The flags register of a flagsof, from here; none where the form of the operation
        // that computes its result made it, fused.
        std::uint32_t flagsDefined(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (target.RegisterOf[index] != NoRegister)
            {
                return NoRegister;
            }
            return define(source, index, target);
        }

        // cmp of the operands, which leaves the flags a sub's would; and test of the
        // result with itself, which leaves those of and, or and xor.
        void expandCompareFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint8_t width = flagsWidth(source, index);
            if (const std::uint32_t flags = flagsDefined(source, index, target); flags != NoRegister)
            {
                const std::optional<Operand> loaded = foldedLoad(source, index, width, target);
                target.Out.leaving(flags, codeOf(Code::Compare), width, { operandOf(source, index, 0, target), loaded ? *loaded : readOf(source, index, 1, width, target) }, index, loaded ? landingOf(target) : NoLabel);
            }
        }

        // Whether it is the flags of two floats of the type compared.
        template <bil::Type Compared>
        bool comparesFloatFlags(const CoverSource& source, std::uint32_t index)
        {
            return computesFlags<bil::FlagsKind::FloatCompare>(source, index) && bil::widthOf(source.Code.Operations[index].Auxiliary) == Compared;
        }

        // ucomiss or ucomisd of the operands, which leaves the flags COMISS and UCOMISS do;
        // of the load of operand 1 where Demand folds it in.
        template <bil::Type Compared>
        void expandFloatCompareFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            constexpr bool Single = Compared == bil::Type::F32;
            constexpr Code Comparison = Single ? Code::CompareSingles : Code::CompareDoubles;
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const std::uint32_t load = target.Wanted.Loads[index];
            if (load != Demand::NoFold)
            {
                const Memory memory = accessedMemory(source, load, Single ? 4 : 8, target);
                target.Out.leaving(flags, codeOf(Comparison), Single ? HalfWidth : FullWidth, { operandOf(source, index, 0, target), memoryOperand(memory, Access::Read) }, index, landingOf(target));
                return;
            }
            target.Out.leaving(flags, codeOf(Comparison), VectorWidth, { operandOf(source, index, 0, target), operandOf(source, index, 1, target) }, index);
        }

        void expandTestFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (const std::uint32_t flags = flagsDefined(source, index, target); flags != NoRegister)
            {
                const Operand result = operandOf(source, index, 0, target);
                target.Out.leaving(flags, codeOf(Code::Test), flagsWidth(source, index), { result, result }, index);
            }
        }

        // Whether the slot has a home whose register names its bits 8 to 15 as one, RAX to
        // RBX.
        bool namesHighByte(const CoverSource& source, const bil::Slot& slot)
        {
            const auto named = [&](const Home& home)
            {
                return home.Register.Class == RegisterClass::General && home.Register.Number < HighByteRegisters && home.Whole && home.Offset == slot.Home.Offset && home.Size == sizeOf(slot);
            };
            return std::ranges::any_of(source.Target.Homes, named);
        }

        // Whether an operation after first and before last writes the slot's bytes.
        bool writtenBetween(const CoverSource& source, const bil::Slot& slot, std::uint32_t first, std::uint32_t last)
        {
            for (std::uint32_t at = first + 1; at < last; at++)
            {
                const bil::Operation& operation = source.Code.Operations[at];
                if (operation.Code == bil::Opcode::SetState)
                {
                    const bil::Slot& written = slotOf(source, at);
                    if (written.Home.Offset < slot.Home.Offset + sizeOf(slot) && slot.Home.Offset < written.Home.Offset + sizeOf(written))
                    {
                        return true;
                    }
                }
                else if ((bil::effects(operation.Code) & static_cast<bil::Effects>(bil::Effect::WritesState)) != 0)
                {
                    return true;
                }
            }
            return false;
        }

        // Whether the value is an i32 or an i16 with the byte as its bits 8 to 15.
        bool insertsHighByte(const bil::Operation& operation, std::uint32_t byte)
        {
            return operation.Code == bil::Opcode::Insert && operation.Operands[1] == byte && operation.Immediate == 8 && operation.Auxiliary == 8;
        }

        // Of the flags of an i8's logic: the getstate or the setstate of the part whose
        // value's bits 8 to 15 it is of, anded with a constant, where the part has a home
        // that names those bits as one and holds the value still; else NoOperation. The
        // byte is extracted from the value, or inserted into the one set.
        std::uint32_t highByteTested(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& flags = operations[index];
            if (flags.Code != bil::Opcode::FlagsOf || bil::kindOf(flags.Auxiliary) != bil::FlagsKind::Logic || bil::widthOf(flags.Auxiliary) != bil::Type::I8)
            {
                return NoOperation;
            }
            const bil::Operation& anded = operations[flags.Operands[0]];
            if (anded.Code != bil::Opcode::And || operations[anded.Operands[1]].Code != bil::Opcode::Const)
            {
                return NoOperation;
            }
            const std::uint32_t byte = anded.Operands[0];
            const bil::Operation& extracted = operations[byte];
            const bool extracts = extracted.Code == bil::Opcode::Extract && extracted.Immediate == 8 && extracted.Auxiliary == 8;
            // The part it was last written to, or read from.
            const std::uint32_t value = extracts ? extracted.Operands[0] : byte;
            for (std::uint32_t at = index; at-- > value;)
            {
                const bil::Operation& operation = operations[at];
                const bool set = operation.Code == bil::Opcode::SetState && (extracts ? operation.Operands[0] == value : insertsHighByte(operations[operation.Operands[0]], byte));
                const bool part = set || (extracts && at == value && operation.Code == bil::Opcode::GetState);
                if (part && namesHighByte(source, slotOf(source, at)) && !writtenBetween(source, slotOf(source, at), at, index))
                {
                    return at;
                }
            }
            return NoOperation;
        }

        // The general register LAHF writes bits 8 to 15 of.
        constexpr HostRegister StatusByteRegister{ RegisterClass::General, 0 };

        // Of the status byte as LAHF makes it of the flags, the i8 of their bits ored with
        // bit 1: the flags; else NoOperation.
        std::uint32_t statusByteOf(const CoverSource& source, std::uint32_t value)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& ored = operations[value];
            if (ored.Code != bil::Opcode::Or || ored.DataType != bil::Type::I8 || operations[ored.Operands[1]].Code != bil::Opcode::Const || operations[ored.Operands[1]].Immediate != 2)
            {
                return NoOperation;
            }
            const bil::Operation& truncated = operations[ored.Operands[0]];
            if (truncated.Code != bil::Opcode::Truncate || operations[truncated.Operands[0]].Code != bil::Opcode::FlagsBits)
            {
                return NoOperation;
            }
            return operations[truncated.Operands[0]].Operands[0];
        }

        // Of a setstate of a part whose home is RAX: the flags whose status byte becomes
        // bits 8 to 15 of the value the part holds; else NoOperation.
        std::uint32_t statusStored(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Slot& slot = slotOf(source, index);
            const auto home = [&](const Home& part)
            {
                return part.Register == StatusByteRegister && part.Whole && part.Offset == slot.Home.Offset && part.Size == sizeOf(slot);
            };
            const bil::Operation& insert = operations[operations[index].Operands[0]];
            if (!std::ranges::any_of(source.Target.Homes, home) || insert.Code != bil::Opcode::Insert || insert.Immediate != 8 || insert.Auxiliary != 8)
            {
                return NoOperation;
            }
            // The value it is inserted into: the part's, set or read last.
            const std::uint32_t value = insert.Operands[0];
            const auto same = [&](std::uint32_t at)
            {
                return slotOf(source, at).Home.Offset == slot.Home.Offset && sizeOf(slotOf(source, at)) == sizeOf(slot);
            };
            for (std::uint32_t at = index; at-- > value;)
            {
                const bil::Operation& operation = operations[at];
                const bool part = (operation.Code == bil::Opcode::SetState && operation.Operands[0] == value) || (at == value && operation.Code == bil::Opcode::GetState);
                if (part && same(at) && !writtenBetween(source, slot, at, index))
                {
                    return statusByteOf(source, insert.Operands[1]);
                }
            }
            return NoOperation;
        }

        bool storesStatus(const CoverSource& source, std::uint32_t index)
        {
            return accessesInteger(source, index) && statusStored(source, index) != NoOperation;
        }

        // Of Form::ReadsInstead: the flags.
        std::uint32_t statusInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            values = { statusStored(source, index), NoOperation, NoOperation };
            return 1;
        }

        // LAHF, into the part's home, RAX, where the part is in it: its other bits stay.
        // With residence off, Boundary has the part in the context: the byte made of the
        // flags, stored to its place there.
        void expandStatusIntoHigh(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = slotOf(source, index);
            const std::uint32_t flags = target.RegisterOf[statusStored(source, index)];
            if (residentOf(source, slot, target, false, index))
            {
                const std::optional<HostRegister> resident = residentOf(source, slot, target, true, index);
                target.Out.needing(flags, codeOf(Code::StatusIntoHigh), 64, { hostOperand(*resident, Access::ReadWrite) }, index);
                return;
            }
            const std::uint32_t bits = target.Out.add(bil::Type::I64);
            source.Target.MakeFlags(target.Out, bits, flags, index);
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(bits, Access::ReadWrite), immediateOperand(bil::StatusMask & 0xFF) }, index);
            target.Out.host(codeOf(Code::Or), HalfWidth, { virtualOperand(bits, Access::ReadWrite), immediateOperand(2) }, index);
            homeOf(source, slot, target, false, index);
            Memory home = homeOf(source, slot, target, true, index);
            home.Displacement += 1;
            home.Size = 1;
            target.Out.host(codeOf(Code::Mov), 8, { memoryOperand(home, Access::Write), virtualOperand(bits, Access::Read) }, index);
        }

        bool testsHighByte(const CoverSource& source, std::uint32_t index)
        {
            return highByteTested(source, index) != NoOperation;
        }

        // test of the high byte of the register the part is in, AH to BH, with the
        // constant. With residence off, Boundary has the part in the context: test of its
        // byte there.
        void expandTestHighByte(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& anded = operations[operations[index].Operands[0]];
            const Operand mask = immediateOperand(static_cast<std::int64_t>(operations[anded.Operands[1]].Immediate & 0xFF));
            const bil::Slot& slot = slotOf(source, highByteTested(source, index));
            if (const std::optional<HostRegister> resident = residentOf(source, slot, target, false, index))
            {
                target.Out.leaving(flags, codeOf(Code::TestHigh), 8, { hostOperand(*resident, Access::Read), mask }, index);
                return;
            }
            Memory home = homeOf(source, slot, target, false, index);
            home.Displacement += 1;
            home.Size = 1;
            target.Out.leaving(flags, codeOf(Code::Test), 8, { memoryOperand(home, Access::Read), mask }, index);
        }

        // Instruction on a copy of operand 0, and of operand 1 where Operands is 2, in the
        // operation's bits; where Passes, it reads the flags before, the operand after
        // those, as its own: CF, which inc and dec keep, and adc and sbb add or subtract.
        template <Code Instruction, std::uint32_t Operands, bool Passes>
        void expandComputedFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const std::uint8_t width = flagsWidth(source, index);
            const std::uint32_t computed = target.Out.add(bil::widthOf(source.Code.Operations[index].Auxiliary));
            target.Out.copy(virtualOperand(computed, Access::Write), operandOf(source, index, 0, target), index);
            const Operand result = virtualOperand(computed, Access::ReadWrite);
            const std::uint32_t before = Passes ? target.RegisterOf[source.Code.Operations[index].Operands[Operands]] : NoRegister;
            if constexpr (Operands == 2)
            {
                const Operand second = readOf(source, index, 1, width, target);
                if constexpr (Passes)
                {
                    target.Out.passing(before, flags, codeOf(Instruction), width, { result, second }, index);
                }
                else
                {
                    target.Out.leaving(flags, codeOf(Instruction), width, { result, second }, index);
                }
            }
            else if constexpr (Passes)
            {
                target.Out.passing(before, flags, codeOf(Instruction), width, { result }, index);
            }
            else
            {
                target.Out.leaving(flags, codeOf(Instruction), width, { result }, index);
            }
        }

        std::optional<std::uint64_t> knownOperand(const CoverSource& source, std::uint32_t index, std::uint32_t position);

        // Whether it is a flagsof of Kind of 32 bits, whose operand 1 the block has known:
        // a count, or a bit's number, the instruction holds as an immediate. A shift's or
        // a rotate's by a count that is zero modulo 32 is the flags before, which the
        // lifter leaves as they are.
        template <bil::FlagsKind Kind>
        bool computesFlagsByConstant(const CoverSource& source, std::uint32_t index)
        {
            const std::optional<std::uint64_t> known = knownOperand(source, index, 1);
            const bool counted = Kind != bil::FlagsKind::BitTest;
            return computesFlags<Kind>(source, index) && flagsWidth(source, index) == HalfWidth && known && (!counted || (*known & 31) != 0);
        }

        // A flagsof the interpreter computes by the host's instruction, on the flags before:
        // Instruction on operand 0, on a copy of it where the instruction writes it, and
        // operand 1's constant modulo 32, the flags before, operand 2, read as its own.
        template <Code Instruction>
        void expandPassingFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const Operand count = immediateOperand(static_cast<std::int64_t>(*knownOperand(source, index, 1) & 31));
            const std::uint32_t before = target.RegisterOf[source.Code.Operations[index].Operands[2]];
            if constexpr (Instruction == Code::BitTestPassing)
            {
                target.Out.passing(before, flags, codeOf(Instruction), HalfWidth, { operandOf(source, index, 0, target), count }, index);
            }
            else
            {
                const std::uint32_t computed = target.Out.add(bil::Type::I32);
                target.Out.copy(virtualOperand(computed, Access::Write), operandOf(source, index, 0, target), index);
                target.Out.passing(before, flags, codeOf(Instruction), HalfWidth, { virtualOperand(computed, Access::ReadWrite), count }, index);
            }
        }

        // RAX and RDX, which div and idiv divide in: the guest's EAX's and EDX's homes,
        // whose values allocation moves elsewhere before the division writes them. The
        // general form moves in and out by host movs, which allocation sees write and read
        // the registers; the narrow one copies, a value already there staying, a result
        // an alias of the register until something writes it.
        constexpr HostRegister QuotientRegister{ RegisterClass::General, 0 };
        constexpr HostRegister RemainderRegister{ RegisterClass::General, 2 };

        // Whether the block sets the part whole after the operation at index, before
        // anything reads the part, leaves, or is a guest instruction a hook or a watch
        // sees: its value there is no one's. What the operation's form folds that leaves,
        // a division's remainder and the check of its quotient, Demand::Divided, leaves by
        // the form's own fault, and is passed.
        bool overwritten(const CoverSource& source, std::uint32_t index, const Home& part, const Demand& wanted)
        {
            const std::span<const bil::Operation> operations = source.Code.Operations;
            const Demand::Division folded = index < wanted.Divided.size() ? wanted.Divided[index] : Demand::Division{};
            for (std::size_t at = index + 1; at < operations.size(); at++)
            {
                const bil::Operation& operation = operations[at];
                if (at == folded.Remainder || at == folded.Check)
                {
                    continue;
                }
                if (operation.Source != operations[at - 1].Source)
                {
                    const auto marker = std::ranges::find(source.Markers, operation.Source, &Marker::At);
                    if (marker == source.Markers.end() || marker->Hooked || marker->Watched)
                    {
                        return false;
                    }
                }
                const bil::Effects effects = bil::effects(operation.Code);
                if (bil::has(effects, bil::Effect::Leaves))
                {
                    return false;
                }
                if (operation.Code != bil::Opcode::GetState && operation.Code != bil::Opcode::SetState)
                {
                    if (bil::has(effects, bil::Effect::ReadsState))
                    {
                        return false;
                    }
                    continue;
                }
                const bil::Slot& slot = slotOf(source, static_cast<std::uint32_t>(at));
                const std::uint32_t first = slot.Home.Offset;
                const std::uint32_t end = first + sizeOf(slot);
                if (end <= part.Offset || first >= part.Offset + part.Size)
                {
                    continue;
                }
                return operation.Code == bil::Opcode::SetState && first <= part.Offset && end >= part.Offset + part.Size;
            }
            return false;
        }

        // The guest state the registers are homes of, in the context alone from here: a
        // form that needs them stores it, and settles the homes after. Found, a part that
        // the block overwrites before anything sees it stays in its home, unstored: a
        // fault before it is set finds there what the form left.
        void freeHomes(const CoverSource& source, CoverTarget& target, std::initializer_list<HostRegister> registers, std::uint32_t index)
        {
            const Host& host = source.Target;
            for (std::size_t part = 0; part < host.Homes.size(); part++)
            {
                if (std::ranges::find(registers, host.Homes[part].Register) == registers.end())
                {
                    continue;
                }
                if (target.Found && target.Held.Home[part] && overwritten(source, index, host.Homes[part], target.Wanted))
                {
                    target.Held.Slot[part] = false;
                    continue;
                }
                bring(target.Out, host, target.Edge, target.Held, part, Location::Slot, index);
                target.Held.Home[part] = false;
            }
        }

        // Whether the host divides it as the handler does: unsigned in 32 or 64 bits, an
        // i16 among them zero-extended; signed only of a type of its own width.
        template <bool Signed>
        bool dividesWhole(const CoverSource& source, std::uint32_t index)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            return type == bil::Type::I32 || type == bil::Type::I64 || (!Signed && type == bil::Type::I16);
        }

        // div or idiv in RDX and RAX. Where the handler stops, the form stops too, before
        // the division: a zero divisor, and of a signed one the least value by -1, the one
        // value whose negation overflows.
        template <bool Signed, bool Remainder>
        void expandDivide(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint8_t width = computedWidth(source.Code.Operations[index].DataType);
            const Operand divisor = operandOf(source, index, 1, target);
            const std::uint32_t nonzero = target.Out.label();
            target.Out.host(codeOf(Code::Test), width, { divisor, divisor }, index);
            target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::NotEqual), NoWidth, { labelOperand(nonzero) }, index, NoRegister);
            exitStopping(source, index, target, StopReason::Fault, FaultKind::Arithmetic);
            target.Out.bind(nonzero);
            if constexpr (Signed)
            {
                const std::uint32_t fits = target.Out.label();
                target.Out.host(codeOf(Code::Compare), width, { divisor, immediateOperand(-1) }, index);
                target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::NotEqual), NoWidth, { labelOperand(fits) }, index, NoRegister);
                const std::uint32_t negated = target.Out.add(source.Code.Operations[index].DataType);
                target.Out.copy(virtualOperand(negated, Access::Write), operandOf(source, index, 0, target), index);
                target.Out.host(codeOf(Code::Neg), width, { virtualOperand(negated, Access::ReadWrite) }, index);
                target.Out.conditional(codeOf(Code::JumpIf), conditionOf(Condition::NotOverflow), NoWidth, { labelOperand(fits) }, index, NoRegister);
                exitStopping(source, index, target, StopReason::Fault, FaultKind::Arithmetic);
                target.Out.bind(fits);
            }
            freeHomes(source, target, { QuotientRegister, RemainderRegister }, index);
            target.Out.host(codeOf(Code::Mov), width, { hostOperand(QuotientRegister, Access::Write), operandOf(source, index, 0, target) }, index);
            if constexpr (Signed)
            {
                target.Out.host(codeOf(Code::SignIntoHigh), width, { hostOperand(RemainderRegister, Access::Write), hostOperand(QuotientRegister, Access::Read) }, index);
            }
            else
            {
                target.Out.host(codeOf(Code::Mov), HalfWidth, { hostOperand(RemainderRegister, Access::Write), immediateOperand(0) }, index);
            }
            target.Out.host(codeOf(Signed ? Code::DivideSigned : Code::DivideUnsigned), width, { hostOperand(RemainderRegister, Access::ReadWrite), hostOperand(QuotientRegister, Access::ReadWrite), divisor }, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::Mov), width, { virtualOperand(result, Access::Write), hostOperand(Remainder ? RemainderRegister : QuotientRegister, Access::Read) }, index);
            settle(target.Out, source.Target, target.Edge, target.Held, index);
        }

        // Whether it is a narrow division's quotient or remainder, of the signedness, as
        // lower/Division.hpp has one.
        template <bool Signed>
        bool dividesNarrow(const CoverSource& source, std::uint32_t index)
        {
            const NarrowDivision division = narrowDivisionOf(source.Code, index);
            return division.Found && division.Signed == Signed;
        }

        // Of Form::ReadsInstead: the dividend's high and low halves and the divisor.
        std::uint32_t narrowInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            const NarrowDivision division = narrowDivisionOf(source.Code, index);
            values = { division.High, division.Low, division.Divisor };
            return 3;
        }

        // div or idiv of the divisor's width, of the dividend's halves copied into RDX and
        // RAX: where the guest's DIV or IDIV faults, at a zero divisor or a quotient past
        // that width, the host's does, the fault the access landings take. The quotient or
        // the remainder, extended to the operation's type, where a register reads it; with
        // Demand::Divided, the remainder's too, and the truncations of the two to the
        // width, which are the registers' own: a division of 32 bits clears the bits above,
        // one of 16 leaves them. The check of the quotient is the fault's own.
        template <bool Signed, bool Remainder>
        void expandNarrowDivision(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const NarrowDivision division = narrowDivisionOf(source.Code, index);
            const auto width = static_cast<std::uint8_t>(division.Width);
            freeHomes(source, target, { QuotientRegister, RemainderRegister }, index);
            // Copied whole: a division of 16 bits reads only the low bits.
            target.Out.copy(hostOperand(QuotientRegister, Access::Write), virtualOperand(target.RegisterOf[division.Low], Access::Read), index);
            target.Out.copy(hostOperand(RemainderRegister, Access::Write), virtualOperand(target.RegisterOf[division.High], Access::Read), index);
            target.Out.host(codeOf(Signed ? Code::DivideSigned : Code::DivideUnsigned), width, { hostOperand(RemainderRegister, Access::ReadWrite), hostOperand(QuotientRegister, Access::ReadWrite), virtualOperand(target.RegisterOf[division.Divisor], Access::Read) }, index, landingOf(target));
            // The value in the register, of width bits, as the operation's: a copy where
            // the register holds it so, else an extension.
            const auto give = [&](std::uint32_t operation, HostRegister from)
            {
                const bool narrow = source.Code.Operations[operation].DataType != source.Code.Operations[index].DataType;
                if (!narrow && !target.Wanted.Registered[operation])
                {
                    return;
                }
                const std::uint32_t result = define(source, operation, target);
                Code extension = Code::MovZeroExtend;
                if (width == HalfWidth && (narrow || !Signed))
                {
                    target.Out.copy(virtualOperand(result, Access::Write), hostOperand(from, Access::Read), index);
                    return;
                }
                if (Signed && !narrow)
                {
                    extension = width == HalfWidth ? Code::MovSignExtendHalf : Code::MovSignExtend;
                }
                target.Out.host(codeOf(extension), width, { virtualOperand(result, Access::Write), hostOperand(from, Access::Read) }, index);
            };
            give(index, Remainder ? RemainderRegister : QuotientRegister);
            if constexpr (!Remainder)
            {
                const Demand::Division& folded = target.Wanted.Divided[index];
                for (const auto& [operation, from] : { std::pair{ folded.Remainder, RemainderRegister }, std::pair{ folded.QuotientLow, QuotientRegister }, std::pair{ folded.RemainderLow, RemainderRegister } })
                {
                    if (operation != Demand::NoFold)
                    {
                        give(operation, from);
                    }
                }
            }
            settle(target.Out, source.Target, target.Edge, target.Held, index);
        }

        // Of a copy's or a fill's count, a select of a bit of guest state, as the
        // lifter's of DF: where the bit is clear, a count that is a value of 32 bits
        // zero-extended or a constant of them, and where it is set, that count negated.
        // Nothing sets the bit's slot between its read and the copy. The select's operands
        // 0 and 2: the bit, and the count.
        struct DirectedCount
        {
            std::uint32_t Bit = 0;
            std::uint32_t Upward = 0;
        };

        std::optional<DirectedCount> directedCount(const CoverSource& source, std::uint32_t index)
        {
            const std::span<const bil::Operation> operations = source.Code.Operations;
            const bil::Operation& count = operations[operations[index].Operands[2]];
            if (count.Code != bil::Opcode::Select)
            {
                return std::nullopt;
            }
            const std::uint32_t bit = count.Operands[0];
            const bil::Operation& read = operations[bit];
            if (read.Code != bil::Opcode::GetState || read.DataType != bil::Type::I1)
            {
                return std::nullopt;
            }
            const bil::Operation& downward = operations[count.Operands[1]];
            const bil::Operation& upward = operations[count.Operands[2]];
            if (upward.Code == bil::Opcode::Const)
            {
                if (downward.Code != bil::Opcode::Const || upward.Immediate > UINT32_MAX || downward.Immediate != 0 - upward.Immediate)
                {
                    return std::nullopt;
                }
            }
            else if (upward.Code != bil::Opcode::ZeroExtend || bil::bitWidth(operandType(source, count.Operands[2], 0)) > 32 || downward.Code != bil::Opcode::Neg || downward.Operands[0] != count.Operands[2])
            {
                return std::nullopt;
            }
            for (std::uint32_t at = bit + 1; at < index; at++)
            {
                const bil::Operation& between = operations[at];
                if (bil::has(bil::effects(between.Code), bil::Effect::WritesState) && (between.Code != bil::Opcode::SetState || between.Immediate == read.Immediate))
                {
                    return std::nullopt;
                }
            }
            return DirectedCount{ .Bit = bit, .Upward = count.Operands[2] };
        }

        // RDI, RCX, and RSI or RAX, which REP MOVS and REP STOS address, count and store
        // from: the guest's EDI's, ECX's, ESI's and EAX's homes, moved as division's are.
        constexpr HostRegister StringValueRegister{ RegisterClass::General, 0 };
        constexpr HostRegister StringCountRegister{ RegisterClass::General, 1 };
        constexpr HostRegister StringSourceRegister{ RegisterClass::General, 6 };
        constexpr HostRegister StringDestinationRegister{ RegisterClass::General, 7 };

        // Whether the host's REP MOVS or REP STOS does it: of elements of 8, 16 or 32
        // bits, where the guest's addresses are the host's, without based addressing.
        bool repeatsString(const CoverSource& source, std::uint32_t index)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            return &source.Target == &amd64::host(false) && (type == bil::Type::I8 || type == bil::Type::I16 || type == bil::Type::I32);
        }

        // And its count is directed, directedCount.
        bool repeatsDirected(const CoverSource& source, std::uint32_t index)
        {
            return repeatsString(source, index) && directedCount(source, index).has_value();
        }

        // Of Form::ReadsInstead: the addresses, or the address and the value, and the
        // directed count's register where it is not a constant.
        std::uint32_t directedInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const DirectedCount count = *directedCount(source, index);
            values[0] = operation.Operands[0];
            values[1] = operation.Operands[1];
            if (source.Code.Operations[count.Upward].Code == bil::Opcode::Const)
            {
                return 2;
            }
            values[2] = count.Upward;
            return 3;
        }

        // REP STOS of operand 1, or REP MOVS from operand 1, at operand 0, as many
        // elements as operand 2 counts: downward where it is negative; none where it is
        // zero. A fault goes on at the block's landing, with the direction flag cleared
        // there (see FaultHandler) and nothing marked, as the handler's. Then the marks
        // of the pages it wrote: from the lower of where it started and an element past
        // where it stopped, to the higher of where it started and an element before
        // where it stopped, and that element's last byte. The branches are the
        // encoder's, within an instruction: a label here would have allocation store
        // what is live at it. Directed, the count is the select's, directedCount: RCX is
        // its count where the bit is clear, and the run downward where the bit, tested
        // in its byte, is set. The additions that advance its addresses, Demand::Advanced,
        // are RDI's and RSI's values after the run.
        template <bool Copies, bool Directed>
        void expandString(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            Builder& out = target.Out;
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(source.Code.Operations[index].DataType));
            const std::int32_t size = width / 8;
            const Operand destination = operandOf(source, index, 0, target);
            const Operand from = operandOf(source, index, 1, target);
            const HostRegister fromRegister = Copies ? StringSourceRegister : StringValueRegister;
            Operand count{};
            if constexpr (Directed)
            {
                const bil::Operation& upward = source.Code.Operations[directedCount(source, index)->Upward];
                count = upward.Code == bil::Opcode::Const ? immediateOperand(static_cast<std::int64_t>(upward.Immediate)) : virtualOperand(target.RegisterOf[directedCount(source, index)->Upward], Access::Read);
            }
            else
            {
                count = operandOf(source, index, 2, target);
            }
            freeHomes(source, target, { StringDestinationRegister, StringCountRegister, fromRegister }, index);
            out.host(codeOf(Code::Mov), HalfWidth, { hostOperand(StringDestinationRegister, Access::Write), destination }, index);
            out.host(codeOf(Code::Mov), HalfWidth, { hostOperand(fromRegister, Access::Write), from }, index);
            out.host(codeOf(Code::Mov), Directed ? HalfWidth : FullWidth, { hostOperand(StringCountRegister, Access::Write), count }, index);
            Memory written = hostMemory(StringDestinationRegister, 0, static_cast<std::uint8_t>(size));
            written.Guest = true;
            if constexpr (Directed)
            {
                const bil::Slot& slot = source.Code.Layout->slot(static_cast<std::uint32_t>(source.Code.Operations[directedCount(source, index)->Bit].Immediate));
                const Memory home = homeOf(source, slot, target, false, index);
                const std::uint32_t flags = out.flags();
                out.leaving(flags, codeOf(Code::Test), ByteWidth, { memoryOperand(home, Access::Read), immediateOperand(std::int64_t{ 1 } << slot.Home.Bit) }, index);
                out.conditional(codeOf(Copies ? Code::MoveStringDownWhere : Code::StoreStringDownWhere), conditionOf(Condition::NotEqual), width, { hostOperand(StringDestinationRegister, Access::ReadWrite), hostOperand(StringCountRegister, Access::ReadWrite), hostOperand(fromRegister, Copies ? Access::ReadWrite : Access::Read), memoryOperand(written, Access::Write) }, index, flags, landingOf(target));
            }
            else
            {
                out.host(codeOf(Copies ? Code::MoveString : Code::StoreString), width, { hostOperand(StringDestinationRegister, Access::ReadWrite), hostOperand(StringCountRegister, Access::ReadWrite), hostOperand(fromRegister, Copies ? Access::ReadWrite : Access::Read), memoryOperand(written, Access::Write) }, index, landingOf(target));
            }
            const auto bound = [&](std::int32_t past, std::uint8_t condition)
            {
                const std::uint32_t at = out.add(bil::Type::I32);
                const std::uint32_t other = out.add(bil::Type::I32);
                out.copy(virtualOperand(at, Access::Write), destination, index);
                out.host(codeOf(Code::AddAddressImmediate), HalfWidth, { virtualOperand(other, Access::Write), hostOperand(StringDestinationRegister, Access::Read), immediateOperand(past) }, index);
                out.host(codeOf(Code::Compare), HalfWidth, { virtualOperand(at, Access::Read), virtualOperand(other, Access::Read) }, index);
                out.conditional(codeOf(Code::MoveIf), condition, HalfWidth, { virtualOperand(at, Access::ReadWrite), virtualOperand(other, Access::Read) }, index, NoRegister);
                return at;
            };
            const std::uint32_t low = bound(size, conditionOf(Condition::Above));
            const std::uint32_t high = bound(-size, conditionOf(Condition::Below));
            const MarkMap with = markMapOf(source, target, index);
            const std::uint32_t firstPage = pageOf(out, with, low, 0, HalfWidth, index);
            const std::uint32_t lastPage = pageOf(out, with, high, size - 1, HalfWidth, index);
            Memory mark = hostMemory({}, 0, 1);
            mark.Base = with.Map;
            mark.Adds = true;
            mark.Added = { .Virtual = true, .Host = {}, .Number = firstPage };
            out.host(codeOf(Code::MarkPages), HalfWidth, { virtualOperand(firstPage, Access::ReadWrite), virtualOperand(lastPage, Access::Read), count, memoryOperand(mark, Access::Write) }, index);
            // Copies of the registers, which allocation has them be until they are written.
            const std::array<HostRegister, 2> advancedRegister = { StringDestinationRegister, StringSourceRegister };
            for (std::size_t address = 0; address < advancedRegister.size(); address++)
            {
                if (const std::uint32_t sum = target.Wanted.Advanced[index][address]; sum != Demand::NoFold)
                {
                    out.copy(virtualOperand(define(source, sum, target), Access::Write), hostOperand(advancedRegister[address], Access::Read), index);
                }
            }
            settle(target.Out, source.Target, target.Edge, target.Held, index);
        }

        // BT of a bit a register numbers: the flags before, operand 2, read as its own.
        bool testsBitByRegister(const CoverSource& source, std::uint32_t index)
        {
            return computesFlags<bil::FlagsKind::BitTest>(source, index) && flagsWidth(source, index) == HalfWidth && !knownOperand(source, index, 1);
        }

        void expandBitTestByRegister(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const std::uint32_t before = target.RegisterOf[source.Code.Operations[index].Operands[2]];
            target.Out.passing(before, flags, codeOf(Code::BitTestPassingBy), HalfWidth, { operandOf(source, index, 0, target), operandOf(source, index, 1, target) }, index);
        }

        // CL, which a shift's count is in: the guest's ECX's home.
        constexpr HostRegister CountRegister{ RegisterClass::General, 1 };

        template <bil::FlagsKind Kind>
        bool computesFlagsByRegister(const CoverSource& source, std::uint32_t index)
        {
            return computesFlags<Kind>(source, index) && flagsWidth(source, index) == HalfWidth && !knownOperand(source, index, 1);
        }

        // expandPassingFlags of a count in a register: moved to CL, the guest state there
        // in the context while it is.
        template <Code Instruction>
        void expandPassingFlagsByRegister(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const std::uint32_t before = target.RegisterOf[source.Code.Operations[index].Operands[2]];
            const std::uint32_t computed = target.Out.add(bil::Type::I32);
            target.Out.copy(virtualOperand(computed, Access::Write), operandOf(source, index, 0, target), index);
            freeHomes(source, target, { CountRegister }, index);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { hostOperand(CountRegister, Access::Write), operandOf(source, index, 1, target) }, index);
            target.Out.passing(before, flags, codeOf(Instruction), HalfWidth, { virtualOperand(computed, Access::ReadWrite), hostOperand(CountRegister, Access::Read) }, index);
            settle(target.Out, source.Target, target.Edge, target.Held, index);
        }

        bool multipliesSignedFlags(const CoverSource& source, std::uint32_t index)
        {
            return computesFlags<bil::FlagsKind::MultiplySigned>(source, index) && flagsWidth(source, index) == HalfWidth;
        }

        // imul on the status flags all clear, as the interpreter runs it: they are those
        // an add of 0 to 1 leaves.
        void expandSignedMultiplyFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = flagsDefined(source, index, target);
            if (flags == NoRegister)
            {
                return;
            }
            const std::uint32_t one = target.Out.add(bil::Type::I32);
            const std::uint32_t clear = target.Out.add(bil::Type::Flags);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(one, Access::Write), immediateOperand(1) }, index);
            target.Out.leaving(clear, codeOf(Code::Add), HalfWidth, { virtualOperand(one, Access::ReadWrite), immediateOperand(0) }, index);
            const std::uint32_t computed = target.Out.add(bil::Type::I32);
            target.Out.copy(virtualOperand(computed, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.passing(clear, flags, codeOf(Code::MultiplyPassing), HalfWidth, { virtualOperand(computed, Access::ReadWrite), operandOf(source, index, 1, target) }, index);
        }

        // A count or a bit's number its instruction holds: operand 1, which then has no
        // register, known through a zero extension or not.
        std::uint8_t countImmediates(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Operations[source.Code.Operations[index].Operands[1]].Code == bil::Opcode::Const ? SecondImmediate : std::uint8_t{ 0 };
        }

        // What a flagsof of two operands takes as an immediate: operand 1, in its bits.
        std::uint8_t flagsImmediates(const CoverSource& source, std::uint32_t index)
        {
            return immediateAt(source, index, 1, flagsWidth(source, index)) ? SecondImmediate : std::uint8_t{ 0 };
        }

        // An i1 that is the flags register's, by condition: in the host's flags, and in a
        // register, where one is demanded, set by a read of them.
        void readCondition(const CoverSource& source, std::uint32_t index, CoverTarget& target, std::uint8_t condition)
        {
            const std::uint32_t flags = target.RegisterOf[source.Code.Operations[index].Operands[0]];
            target.ConditionOf[index] = { .Flags = flags, .Condition = condition };
            if (target.Wanted.Registered[index])
            {
                const std::uint32_t made = define(source, index, target);
                target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(made, Access::Write), immediateOperand(0) }, index);
                target.Out.conditional(codeOf(Code::Set), condition, ByteWidth, { virtualOperand(made, Access::ReadWrite) }, index, flags);
                target.Out.truth(flags, condition, made);
            }
        }

        // The i386's condition numbers are amd64's.
        void expandCondition(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            readCondition(source, index, target, static_cast<std::uint8_t>(source.Code.Operations[index].Immediate & 15));
        }

        // The condition that is a flag set: AF has none.
        std::optional<Condition> conditionOfFlag(bil::Flag flag) noexcept
        {
            switch (flag)
            {
            case bil::Flag::CF:
                return Condition::Below;
            case bil::Flag::PF:
                return Condition::Parity;
            case bil::Flag::ZF:
                return Condition::Equal;
            case bil::Flag::SF:
                return Condition::Sign;
            case bil::Flag::OF:
                return Condition::Overflow;
            default:
                return std::nullopt;
            }
        }

        bool readsConditionFlag(const CoverSource& source, std::uint32_t index)
        {
            return conditionOfFlag(static_cast<bil::Flag>(source.Code.Operations[index].Immediate)).has_value();
        }

        void expandFlagBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            readCondition(source, index, target, conditionOf(*conditionOfFlag(static_cast<bil::Flag>(source.Code.Operations[index].Immediate))));
        }

        // The flags register read into the result, its status bits kept.
        void expandFlagsBits(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            source.Target.MakeFlags(target.Out, result, target.RegisterOf[source.Code.Operations[index].Operands[0]], index);
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(bil::StatusMask) }, index);
        }

        // The value's status bits made the host's flags, the others clear: DF, which the
        // host's code has clear, and TF.
        void expandFlagsFrom(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t bits = target.Out.add(bil::Type::I64);
            target.Out.copy(virtualOperand(bits, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(bits, Access::ReadWrite), immediateOperand(bil::StatusMask) }, index);
            source.Target.RestoreFlags(target.Out, bits, define(source, index, target), index);
        }

        // A register holds its value zero-extended, so a wider type's is the same register's.
        void expandZeroExtend(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
        }

        bool insertsByte(const CoverSource& source, std::uint32_t index);

        // Whether it zero-extends an i1 to an i8, SETcc's byte, which only an insert of a
        // register's low byte reads, as SETNZ DL's: the insert takes the condition from the
        // flags, setcc into its own register. Not one another reads in a register, as SBB
        // AL, AL's borrow is, a copy of the i1's register where the flags it was of may no
        // longer stand.
        bool extendsBit(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& operation = operations[index];
            if (operation.DataType != bil::Type::I8 || operations[operation.Operands[0]].DataType != bil::Type::I1)
            {
                return false;
            }
            std::uint32_t readers = 0;
            bool inserted = false;
            for (std::uint32_t later = index + 1; later < operations.size(); later++)
            {
                const bil::Operation& reader = operations[later];
                const std::uint32_t operands = bil::operandCount(reader);
                for (std::uint32_t operand = 0; operand < operands; operand++)
                {
                    if (reader.Operands[operand] == index)
                    {
                        readers++;
                        inserted = operand == 1 && insertsByte(source, later);
                    }
                }
            }
            return readers == 1 && inserted;
        }

        // Of an i1 the flags hold: the same condition, its truth 0 or 1 in any width, and
        // a register of it, where one is demanded, set by a read of the flags. Else, or
        // where the i1 has a register already, a copy of that.
        void expandZeroExtendBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const FlagRead held = heldOf(source, index, 0, target);
            if (held.Flags != NoRegister)
            {
                target.ConditionOf[index] = held;
            }
            const bool made = target.RegisterOf[source.Code.Operations[index].Operands[0]] != NoRegister;
            if (held.Flags == NoRegister || made)
            {
                expandZeroExtend(source, index, target);
                return;
            }
            if (target.Wanted.Registered[index])
            {
                const std::uint32_t result = define(source, index, target);
                target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(result, Access::Write), immediateOperand(0) }, index);
                target.Out.conditional(codeOf(Code::Set), held.Condition, ByteWidth, { virtualOperand(result, Access::ReadWrite) }, index, held.Flags);
            }
        }

        constexpr bil::TypeMask WideTypeMask = bil::maskOf(bil::Type::I32) | bil::maskOf(bil::Type::I64);

        // Whether the rounding mode value is the RC of the guest's MXCSR as it is at
        // index: its two bits from bit 13.
        bool isControlRounding(const CoverSource& source, std::uint32_t value, std::uint32_t index)
        {
            constexpr std::uint64_t RoundingBit = 13;
            constexpr std::uint32_t RoundingBits = 2;
            const bil::Operation& mode = source.Code.Operations[value];
            return mode.Code == bil::Opcode::Extract && mode.Immediate == RoundingBit && mode.Auxiliary == RoundingBits && isControlAt(source, source.Target.VectorControl.Register, mode.Operands[0], index);
        }

        // Whether it makes an f32 of an i32 or an i64, rounded as the guest's MXCSR as it
        // is there says: the mode, operand 1, is that register's RC, its two bits from
        // bit 13. cvtsi2ss rounds by the host's MXCSR, which then holds the guest's.
        // And an f64 of one, by cvtsi2sd.
        template <bil::Type Float>
        bool convertsToScalar(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return operation.DataType == Float && bil::isIn(operandType(source, index, 0), WideTypeMask) && isControlRounding(source, operation.Operands[1], index);
        }

        template <Code Instruction>
        void expandConvertToScalar(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            controlHome(source, target, source.Target.VectorControl.Register, index);
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(operandType(source, index, 0)));
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // Whether it truncates an f32 to an i32 or an i64: cvttss2si, which gives the most
        // negative value for a NaN and for one out of range, as bIL does. And an f64, by
        // cvttsd2si.
        template <bil::Type Float>
        bool truncatesScalar(const CoverSource& source, std::uint32_t index)
        {
            return operandType(source, index, 0) == Float && bil::isIn(source.Code.Operations[index].DataType, WideTypeMask);
        }

        template <Code Instruction>
        void expandTruncateScalar(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(source.Code.Operations[index].DataType));
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        template <bil::Type Float>
        bool comparesScalars(const CoverSource& source, std::uint32_t index)
        {
            return operandType(source, index, 0) == Float;
        }

        // Whether it makes an f64 of an f32, or an f32 of an f64, in the guest's MXCSR as
        // it is there, the environment: cvtss2sd and cvtsd2ss compute by the host's, which
        // then holds the guest's.
        template <bil::Type From, bil::Type To>
        bool convertsScalar(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return operation.DataType == To && operandType(source, index, 0) == From && isControlAt(source, source.Target.VectorControl.Register, operation.Operands[1], index);
        }

        // Operand 0 loaded by the same guest instruction, where Demand folds the load in:
        // its memory, of the width of operand 0's type, which the instruction faults at as
        // the load would.
        template <Code Instruction>
        void expandConvertScalar(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            controlHome(source, target, source.Target.VectorControl.Register, index);
            const std::uint32_t result = define(source, index, target);
            if (const std::uint32_t load = target.Wanted.Loads[index]; load != Demand::NoFold)
            {
                const auto width = static_cast<std::uint8_t>(bil::bitWidth(operandType(source, index, 0)));
                const Memory memory = accessedMemory(source, load, static_cast<std::uint8_t>(width / 8), target);
                target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::Write), memoryOperand(memory, Access::Read) }, index, landingOf(target));
                return;
            }
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // The sign bit of an f64, and every other.
        constexpr std::uint64_t DoubleSign = std::uint64_t{ 1 } << 63;

        // The result becomes operand 0, an f64, by Instruction with Mask, made in a vector
        // register through a general one: its sign changed by xorps, or cleared by andps.
        template <Code Instruction, std::uint64_t Mask>
        void expandSignOfDouble(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t bits = target.Out.add(bil::Type::I64);
            const std::uint32_t mask = target.Out.add(bil::Type::V128);
            target.Out.host(codeOf(Code::Mov), FullWidth, { virtualOperand(bits, Access::Write), immediateOperand(static_cast<std::int64_t>(Mask)) }, index);
            target.Out.host(codeOf(Code::MoveFromGeneralFull), FullWidth, { virtualOperand(mask, Access::Write), virtualOperand(bits, Access::Read) }, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(mask, Access::Read) }, index);
        }

        // Whether it is a float constant other than zero, of an f32 or an f64.
        bool makesScalarConstant(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return (operation.DataType == bil::Type::F32 || operation.DataType == bil::Type::F64) && operation.Immediate != 0;
        }

        // Its bits moved to a vector register from a general one: movd, or movq.
        void expandScalarConstant(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            if (!target.Wanted.Registered[index])
            {
                return;
            }
            const bil::Operation& operation = source.Code.Operations[index];
            const bool full = operation.DataType == bil::Type::F64;
            const std::uint32_t bits = target.Out.add(full ? bil::Type::I64 : bil::Type::I32);
            target.Out.host(codeOf(Code::Mov), full && operation.Immediate > UINT32_MAX ? FullWidth : HalfWidth, { virtualOperand(bits, Access::Write), immediateOperand(static_cast<std::int64_t>(operation.Immediate)) }, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(full ? Code::MoveFromGeneralFull : Code::MoveFromGeneral), full ? FullWidth : HalfWidth, { virtualOperand(result, Access::Write), virtualOperand(bits, Access::Read) }, index);
        }

        // Whether it is a float zero of an f32 or an f64: pxor, whose other bits are
        // nothing to it.
        bool makesScalarZero(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            return (operation.DataType == bil::Type::F32 || operation.DataType == bil::Type::F64) && operation.Immediate == 0;
        }

        // Whether it is a bitcast between a float and the integer of its width: movd and
        // movq, one way or the other.
        bool movesBits(const CoverSource& source, std::uint32_t index)
        {
            const bil::Type to = source.Code.Operations[index].DataType;
            const bil::Type from = operandType(source, index, 0);
            const auto pairs = [&](bil::Type integer, bil::Type real)
            {
                return (to == integer && from == real) || (to == real && from == integer);
            };
            return pairs(bil::Type::I32, bil::Type::F32) || pairs(bil::Type::I64, bil::Type::F64);
        }

        void expandMoveBits(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type to = source.Code.Operations[index].DataType;
            const bool full = to == bil::Type::I64 || to == bil::Type::F64;
            const bool general = to == bil::Type::I32 || to == bil::Type::I64;
            const Code toGeneral = full ? Code::MoveToGeneralFull : Code::MoveToGeneral;
            const Code fromGeneral = full ? Code::MoveFromGeneralFull : Code::MoveFromGeneral;
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(general ? toGeneral : fromGeneral), full ? FullWidth : HalfWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // The x87 control word's precision bits, and the f64 bits rounded off to leave a
        // significand of 24: docs/x87.md.
        constexpr std::int64_t PrecisionMask = 0x300;
        constexpr std::int64_t SingleOddBit = 29;
        constexpr std::int64_t SingleHalf = 0x0FFFFFFF;
        constexpr std::int64_t SingleKept = -0x20000000;

        bool roundsPrecision(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Operations[index].DataType == bil::Type::F64;
        }

        // Operand 0, where the control word, operand 1, has a precision of 24 bits,
        // rounded to it to nearest even in its bits: the odd bit in by bt, and added with
        // the half below it by adc, the bits below cleared; taken by cmovz, as a branch
        // would have every value live across it in the frame.
        void expandRoundPrecision(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t bits = target.Out.add(bil::Type::I64);
            const std::uint32_t rounded = target.Out.add(bil::Type::I64);
            target.Out.host(codeOf(Code::MoveToGeneralFull), FullWidth, { virtualOperand(bits, Access::Write), operandOf(source, index, 0, target) }, index);
            target.Out.copy(virtualOperand(rounded, Access::Write), virtualOperand(bits, Access::Read), index);
            const std::uint32_t odd = target.Out.flags();
            target.Out.leaving(odd, codeOf(Code::BitTest), FullWidth, { virtualOperand(rounded, Access::Read), immediateOperand(SingleOddBit) }, index);
            target.Out.needing(odd, codeOf(Code::AddCarry), FullWidth, { virtualOperand(rounded, Access::ReadWrite), immediateOperand(SingleHalf) }, index);
            target.Out.host(codeOf(Code::And), FullWidth, { virtualOperand(rounded, Access::ReadWrite), immediateOperand(SingleKept) }, index);
            const std::uint32_t single = target.Out.flags();
            target.Out.leaving(single, codeOf(Code::Test), HalfWidth, { operandOf(source, index, 1, target), immediateOperand(PrecisionMask) }, index);
            target.Out.conditional(codeOf(Code::MoveIf), conditionOf(Condition::Equal), FullWidth, { virtualOperand(bits, Access::ReadWrite), virtualOperand(rounded, Access::Read) }, index, single);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::MoveFromGeneralFull), FullWidth, { virtualOperand(result, Access::Write), virtualOperand(bits, Access::Read) }, index);
        }

        // ucomiss, which leaves the flags of an unsigned comparison, and all of zero,
        // parity and carry where either is a NaN. Less and less or equal are so the other
        // way about, above and not below, which no NaN is; unordered is parity. With
        // Swapped, of operand 1 against operand 0.
        template <Code Comparison, std::uint8_t Width, Condition Holds, bool Swapped>
        void expandCompareFloats(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = target.Out.flags();
            const std::uint32_t result = zeroed(source, index, target);
            target.Out.leaving(flags, codeOf(Comparison), Width, { operandOf(source, index, Swapped ? 1 : 0, target), operandOf(source, index, Swapped ? 0 : 1, target) }, index);
            setWhere(target, flags, Holds, result, index);
            target.ConditionOf[index] = { .Flags = flags, .Condition = conditionOf(Holds) };
        }

        // Equal is zero without parity, two conditions of the flags: each read into a
        // register, and the two anded.
        template <Code Comparison, std::uint8_t Width>
        void expandEqualFloats(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t flags = target.Out.flags();
            const std::uint32_t result = define(source, index, target);
            const std::uint32_t ordered = target.Out.add(bil::Type::I1);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(result, Access::Write), immediateOperand(0) }, index);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(ordered, Access::Write), immediateOperand(0) }, index);
            target.Out.leaving(flags, codeOf(Comparison), Width, { operandOf(source, index, 0, target), operandOf(source, index, 1, target) }, index);
            target.Out.conditional(codeOf(Code::Set), conditionOf(Condition::Equal), ByteWidth, { virtualOperand(result, Access::ReadWrite) }, index, flags);
            target.Out.conditional(codeOf(Code::Set), conditionOf(Condition::NotParity), ByteWidth, { virtualOperand(ordered, Access::ReadWrite) }, index, flags);
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(ordered, Access::Read) }, index);
        }

        // The result becomes operand 0, then itself and operand 1 by Instruction, whatever
        // MXCSR holds. minss, maxss and their packed forms give their second operand where
        // either is a NaN and where the two are equal, as bIL's lesser and greater do.
        template <Code Instruction>
        void expandVectorBinary(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            if (const std::optional<Operand> loaded = foldedLoad(source, index, VectorWidth, target))
            {
                target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::ReadWrite), *loaded }, index, landingOf(target));
                return;
            }
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::ReadWrite), secondOf(source, index, result, target) }, index);
        }

        // cmpps, whose predicates are numbered as bIL's.
        void expandCompareSingleLanes(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto predicate = static_cast<std::int64_t>(source.Code.Operations[index].Immediate);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::CompareSingleLanes), VectorWidth, { virtualOperand(result, Access::ReadWrite), operandOf(source, index, 1, target), immediateOperand(predicate) }, index);
        }

        // A vshuffle's lane of four bits, and how many lanes a v128 has of f32s.
        constexpr unsigned ShuffleLaneBits = 4;
        constexpr std::uint64_t SingleLaneCount = 4;

        std::uint64_t shuffleLane(const bil::Operation& operation, unsigned lane)
        {
            return (operation.Immediate >> (ShuffleLaneBits * lane)) & ((1u << ShuffleLaneBits) - 1);
        }

        // Whether it is shufps's shuffle of f32 lanes: the two low lanes from operand 0,
        // the two high ones from operand 1.
        bool shufflesSingleLanes(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const auto fromSecond = [&](unsigned lane)
            {
                const std::uint64_t from = shuffleLane(operation, lane);
                return from >= SingleLaneCount && from < 2 * SingleLaneCount;
            };
            return takesSingleLane(source, index) && shuffleLane(operation, 0) < SingleLaneCount && shuffleLane(operation, 1) < SingleLaneCount && fromSecond(2) && fromSecond(3);
        }

        void expandShuffleSingleLanes(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            constexpr unsigned PickBits = 2;
            const bil::Operation& operation = source.Code.Operations[index];
            std::int64_t picks = 0;
            for (unsigned lane = 0; lane < SingleLaneCount; lane++)
            {
                picks |= static_cast<std::int64_t>(shuffleLane(operation, lane) % SingleLaneCount) << (PickBits * lane);
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::ShuffleSingleLanes), VectorWidth, { virtualOperand(result, Access::ReadWrite), secondOf(source, index, result, target), immediateOperand(picks) }, index);
        }

        // The count, an i64, moved to a vector register, and the lanes shifted by it there:
        // SSE2's shifts count as bIL's do.
        template <Code Instruction>
        void expandShiftLanes(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t count = target.Out.add(bil::Type::V128);
            target.Out.host(codeOf(Code::MoveFromGeneralFull), FullWidth, { virtualOperand(count, Access::Write), operandOf(source, index, 1, target) }, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(count, Access::Read) }, index);
        }

        // Whether it is pshuflw's shuffle of words: the four low ones from operand 0's
        // low four, the four high ones operand 0's own.
        bool shufflesLowWords(const CoverSource& source, std::uint32_t index)
        {
            constexpr unsigned HalfCount = 4;
            const bil::Operation& operation = source.Code.Operations[index];
            if (!takesLanes<bil::LaneFormat::I16x8>(source, index))
            {
                return false;
            }
            for (unsigned lane = 0; lane < HalfCount; lane++)
            {
                if (shuffleLane(operation, lane) >= HalfCount || shuffleLane(operation, lane + HalfCount) != lane + HalfCount)
                {
                    return false;
                }
            }
            return true;
        }

        void expandShuffleLowWords(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            constexpr unsigned HalfCount = 4;
            constexpr unsigned PickBits = 2;
            const bil::Operation& operation = source.Code.Operations[index];
            std::int64_t picks = 0;
            for (unsigned lane = 0; lane < HalfCount; lane++)
            {
                picks |= static_cast<std::int64_t>(shuffleLane(operation, lane)) << (PickBits * lane);
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::ShuffleLowWords), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target), immediateOperand(picks) }, index);
        }

        // pextrw, which leaves the word zero-extended in the general register.
        void expandExtractWord(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto lane = static_cast<std::int64_t>(source.Code.Operations[index].Immediate);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::ExtractWord), HalfWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target), immediateOperand(lane) }, index);
        }

        // pinsrw, which takes the general register's low 16 bits.
        void expandInsertWord(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto lane = static_cast<std::int64_t>(source.Code.Operations[index].Immediate);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::InsertWord), HalfWidth, { virtualOperand(result, Access::ReadWrite), operandOf(source, index, 1, target), immediateOperand(lane) }, index);
        }

        // Whether a lanes' conversion rounds as the guest's MXCSR as it is there says, and
        // whether it truncates: its mode the constant for toward zero.
        bool convertsLanesByControl(const CoverSource& source, std::uint32_t index)
        {
            return isControlRounding(source, source.Code.Operations[index].Operands[1], index);
        }

        bool truncatesLanes(const CoverSource& source, std::uint32_t index)
        {
            constexpr std::uint64_t TowardZero = 3;
            const bil::Operation& mode = source.Code.Operations[source.Code.Operations[index].Operands[1]];
            return mode.Code == bil::Opcode::Const && (mode.Immediate & TowardZero) == TowardZero;
        }

        // cvtdq2ps and cvtps2dq, with the guest's MXCSR in the host's.
        template <Code Instruction>
        void expandConvertLanes(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            controlHome(source, target, source.Target.VectorControl.Register, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // cvttps2dq, whatever MXCSR holds.
        void expandTruncateLanes(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::TruncateSinglesToDoublewords), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // movmskps into the i32's register.
        void expandSignMaskSingleLanes(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::SignMaskSingleLanes), HalfWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // Whether the operation extends an operand of one of From to one of To.
        template <bil::TypeMask From, bil::TypeMask To>
        bool extends(const CoverSource& source, std::uint32_t index)
        {
            return bil::isIn(operandType(source, index, 0), From) && bil::isIn(source.Code.Operations[index].DataType, To);
        }

        // By Instruction, of the operand's bits; an i16's is extended to 32 and narrowed.
        // An operand loaded is its memory operand.
        template <Code Instruction>
        void expandSignExtend(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(operandType(source, index, 0)));
            const std::uint32_t result = define(source, index, target);
            const std::uint32_t load = target.Wanted.Loads[index];
            if (load != Demand::NoFold)
            {
                const Memory memory = accessedMemory(source, load, static_cast<std::uint8_t>(width / 8), target);
                target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::Write), memoryOperand(memory, Access::Read) }, index, landingOf(target));
            }
            else
            {
                target.Out.host(codeOf(Instruction), width, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
            }
            narrow(target.Out, result, type, index);
        }

        // Of an i1: 0, or every bit of the type, which is its negation. Of one the flags
        // hold as the carry, of 32 bits or 64: sbb of the result from itself, from those
        // flags.
        void expandSignExtendBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const FlagRead held = heldOf(source, index, 0, target);
            if (held.Flags != NoRegister && held.Condition == conditionOf(Condition::Below) && computedWidth(type) == bil::bitWidth(type))
            {
                const std::uint32_t result = define(source, index, target);
                // The flags sbb leaves are a flagsof soon after of a value less itself and
                // the carry of the same flags: whatever the value, they are the
                // instruction's.
                std::uint32_t written = NoRegister;
                const auto count = static_cast<std::uint32_t>(source.Code.Operations.size());
                for (std::uint32_t later = index + 1; target.Fuses && later < count && later - index <= FusionReach; later++)
                {
                    const bil::Operation& flagsOf = source.Code.Operations[later];
                    const bool borrowed = flagsOf.Code == bil::Opcode::FlagsOf && bil::kindOf(flagsOf.Auxiliary) == bil::FlagsKind::SubWithBorrow && bil::widthOf(flagsOf.Auxiliary) == type;
                    if (borrowed && flagsOf.Operands[0] == flagsOf.Operands[1] && target.RegisterOf[flagsOf.Operands[2]] == held.Flags && target.RegisterOf[later] == NoRegister)
                    {
                        written = target.Out.add(bil::Type::Flags);
                        target.RegisterOf[later] = written;
                        break;
                    }
                }
                if (written == NoRegister)
                {
                    written = target.Out.flags();
                }
                target.Out.passing(held.Flags, written, codeOf(Code::BorrowMask), computedWidth(type), { virtualOperand(result, Access::Write) }, index);
                return;
            }
            // Another condition, or a narrower type: the bit read from the flags first.
            Operand bit = operandOf(source, index, 0, target);
            if (held.Flags != NoRegister)
            {
                const std::uint32_t made = target.Out.add(bil::Type::I32);
                target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(made, Access::Write), immediateOperand(0) }, index);
                target.Out.conditional(codeOf(Code::Set), held.Condition, ByteWidth, { virtualOperand(made, Access::ReadWrite) }, index, held.Flags);
                bit = virtualOperand(made, Access::Read);
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), bit, index);
            target.Out.host(codeOf(Code::Neg), computedWidth(type), { virtualOperand(result, Access::ReadWrite) }, index);
            narrow(target.Out, result, type, index);
        }

        // The value of the operation's operand at position where the block has it known: a
        // constant, or one zero-extended, which is the same value. A count the lifter
        // widens to the shifted value's type is such a one.
        std::optional<std::uint64_t> knownOperand(const CoverSource& source, std::uint32_t index, std::uint32_t position)
        {
            const bil::Operation* operand = &source.Code.Operations[source.Code.Operations[index].Operands[position]];
            if (operand->Code == bil::Opcode::ZeroExtend)
            {
                operand = &source.Code.Operations[operand->Operands[0]];
            }
            return operand->Code == bil::Opcode::Const ? std::optional(operand->Immediate) : std::nullopt;
        }

        // Whether it shifts an integer by a count the block has known.
        bool shiftsByConstant(const CoverSource& source, std::uint32_t index)
        {
            return computes<bil::IntegerTypeMask>(source, index) && knownOperand(source, index, 1).has_value();
        }

        // The count, a constant the shift holds: the form reads no register for one, known
        // through a zero extension or not.
        std::uint8_t shiftImmediates(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Operations[source.Code.Operations[index].Operands[1]].Code == bil::Opcode::Const ? SecondImmediate : std::uint8_t{ 0 };
        }

        // The flagsof of the same kind, operands and 32 bits soon after a shift or a rotate
        // by a constant of its own, whose flags before the block has by then: the host's
        // instruction leaves both, from those flags. Its index, where there is one.
        std::optional<std::uint32_t> fusedShiftFlags(const CoverSource& source, std::uint32_t index, bil::FlagsKind kind, const CoverTarget& target)
        {
            const bil::Operation& computed = source.Code.Operations[index];
            const auto count = static_cast<std::uint32_t>(source.Code.Operations.size());
            for (std::uint32_t later = index + 1; later < count && later - index <= FusionReach; later++)
            {
                const bil::Operation& operation = source.Code.Operations[later];
                if (operation.Code != bil::Opcode::FlagsOf || bil::kindOf(operation.Auxiliary) != kind || bil::widthOf(operation.Auxiliary) != bil::Type::I32 || target.RegisterOf[later] != NoRegister)
                {
                    continue;
                }
                if (operation.Operands[0] == computed.Operands[0] && operation.Operands[1] == computed.Operands[1] && operation.Operands[2] < index)
                {
                    return later;
                }
            }
            return std::nullopt;
        }

        // The flagsof kind and the instruction that leaves its flags, of a shift's or a
        // rotate's Instruction.
        template <Code Instruction>
        constexpr std::pair<bil::FlagsKind, Code> passingOf() noexcept
        {
            if constexpr (Instruction == Code::ShiftLeft)
            {
                return { bil::FlagsKind::ShiftLeft, Code::ShiftLeftPassing };
            }
            else if constexpr (Instruction == Code::ShiftRight)
            {
                return { bil::FlagsKind::ShiftRight, Code::ShiftRightPassing };
            }
            else if constexpr (Instruction == Code::ShiftRightArithmetic)
            {
                return { bil::FlagsKind::ShiftRightArithmetic, Code::ShiftRightArithmeticPassing };
            }
            else if constexpr (Instruction == Code::RotateLeft)
            {
                return { bil::FlagsKind::RotateLeft, Code::RotateLeftPassing };
            }
            else
            {
                return { bil::FlagsKind::RotateRight, Code::RotateRightPassing };
            }
        }

        // By Instruction, in the type's own bits, by the count modulo them, as bIL counts:
        // the host's instruction would take a count past them modulo its own 32 or 64.
        // Where the block's forms fuse, of 32 bits by a count not zero, a flagsof of it
        // soon after is the flags the instruction leaves from those before: one
        // instruction, the flagsof's own form then making nothing.
        template <Code Instruction>
        void expandShiftByConstant(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned width = bil::bitWidth(operation.DataType);
            const auto count = static_cast<unsigned>(knownOperand(source, index, 1).value_or(0) % width);
            const std::uint32_t result = define(source, index, target);
            const Operand value = operandOf(source, index, 0, target);
            constexpr std::pair<bil::FlagsKind, Code> Passing = passingOf<Instruction>();
            if (const std::optional<std::uint32_t> later = target.Fuses && width == HalfWidth && count != 0 ? fusedShiftFlags(source, index, Passing.first, target) : std::nullopt)
            {
                const std::uint32_t before = target.RegisterOf[source.Code.Operations[*later].Operands[2]];
                const std::uint32_t flags = target.Out.add(bil::Type::Flags);
                target.RegisterOf[*later] = flags;
                target.Out.copy(virtualOperand(result, Access::Write), value, index);
                target.Out.passing(before, flags, codeOf(Passing.second), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(count) }, index);
                return;
            }
            // Left by 1 to 3 bits, of 32 or 64, an address's scale: LEA, which leaves the
            // flags. Whatever the guest's shift leaves of them is its flagsof's.
            if (Instruction == Code::ShiftLeft && count >= 1 && count <= 3 && (width == HalfWidth || width == FullWidth) && value.Kind == OperandKind::Virtual)
            {
                target.Out.host(codeOf(Code::ScaleAddress), static_cast<std::uint8_t>(width), { virtualOperand(result, Access::Write), value, immediateOperand(count) }, index);
                return;
            }
            target.Out.copy(virtualOperand(result, Access::Write), value, index);
            shift(target.Out, Instruction, static_cast<std::uint8_t>(width), result, count, index);
        }

        // Whether it shifts an integer, on a processor that shifts by a register's count:
        // without, the handler does.
        bool shiftsByRegister(const CoverSource& source, std::uint32_t index)
        {
            static const bool Shifts = HostFeatures::detect().BMI2;
            return Shifts && computes<bil::IntegerTypeMask>(source, index);
        }

        // By Instruction, which counts modulo the 32 bits or the 64 it computes in, as
        // bIL counts for a type of as many. For a narrower type the count is cut to the
        // type's bits first, in a register of its own, and the result to them after;
        // where Signed, the value is sign-extended to 32 bits first, so that the bits
        // shifted in are its sign's. One shifted right, zero-extended, leaves none above.
        template <Code Instruction, bool Signed, bool Carries>
        void expandShiftByRegister(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const unsigned width = bil::bitWidth(type);
            const std::uint8_t computed = computedWidth(type);
            Operand value = operandOf(source, index, 0, target);
            Operand count = operandOf(source, index, 1, target);
            if (width < computed)
            {
                const std::uint32_t cut = target.Out.add(type);
                target.Out.copy(virtualOperand(cut, Access::Write), count, index);
                target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(cut, Access::ReadWrite), immediateOperand(width - 1) }, index);
                count = virtualOperand(cut, Access::Read);
                if (Signed)
                {
                    const std::uint32_t extended = target.Out.add(bil::Type::I32);
                    target.Out.host(codeOf(Code::MovSignExtend), static_cast<std::uint8_t>(width), { virtualOperand(extended, Access::Write), value }, index);
                    value = virtualOperand(extended, Access::Read);
                }
            }
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), computed, { virtualOperand(result, Access::Write), value, count }, index);
            if (Carries)
            {
                narrow(target.Out, result, type, index);
            }
        }

        // Of an i32 shift whose count is a byte of an i32's low bits, zero-extended and
        // masked to 5 bits, as the lift has a count in CL: that i32, whose low 5 bits the
        // host's shifts of 32 bits count by alike. NoOperation of any other.
        std::uint32_t countedBy(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const auto operationOf = [&](std::uint32_t value) -> const bil::Operation&
            {
                return operations[value];
            };
            const bil::Operation& masked = operationOf(operations[index].Operands[1]);
            if (operations[index].DataType != bil::Type::I32 || masked.Code != bil::Opcode::And || operationOf(masked.Operands[1]).Code != bil::Opcode::Const || operationOf(masked.Operands[1]).Immediate != 31)
            {
                return NoOperation;
            }
            const bil::Operation& widened = operationOf(masked.Operands[0]);
            if (widened.Code != bil::Opcode::ZeroExtend || operationOf(widened.Operands[0]).Code != bil::Opcode::Extract)
            {
                return NoOperation;
            }
            const bil::Operation& low = operationOf(widened.Operands[0]);
            if (low.Immediate != 0 || low.Auxiliary != 8 || operationOf(low.Operands[0]).DataType != bil::Type::I32)
            {
                return NoOperation;
            }
            return low.Operands[0];
        }

        // The slot of guest state CL is the low byte of, where the i32 shift's count is
        // that byte masked to 5 bits, countedBy, of the value the slot holds there: where
        // it was set last before the shift, or read with none set since. bIL's i32 shifts
        // count modulo 32, as the host's by CL do.
        std::optional<std::uint32_t> countSlot(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const std::uint32_t counted = countedBy(source, index);
            if (counted == NoOperation)
            {
                return std::nullopt;
            }
            const auto home = std::ranges::find(source.Target.Homes, CountRegister, &Home::Register);
            if (home == source.Target.Homes.end())
            {
                return std::nullopt;
            }
            // Whether a slot overlaps the home's bytes.
            const auto overlaps = [&](const bil::Slot& slot)
            {
                return slot.Home.Offset < home->Offset + home->Size && home->Offset < slot.Home.Offset + sizeOf(slot);
            };
            for (std::uint32_t at = index; at-- > 0;)
            {
                const bil::Operation& operation = operations[at];
                if (operation.Code == bil::Opcode::SetState && overlaps(slotOf(source, at)))
                {
                    const bool whole = slotOf(source, at).Home.Offset == home->Offset && sizeOf(slotOf(source, at)) == home->Size;
                    return whole && operation.Operands[0] == counted ? std::optional(static_cast<std::uint32_t>(operation.Immediate)) : std::nullopt;
                }
                if (operation.Code != bil::Opcode::SetState && (bil::effects(operation.Code) & static_cast<bil::Effects>(bil::Effect::WritesState)) != 0)
                {
                    return std::nullopt;
                }
            }
            const bil::Operation& read = operations[counted];
            if (read.Code != bil::Opcode::GetState || slotOf(source, counted).Home.Offset != home->Offset || sizeOf(slotOf(source, counted)) != home->Size)
            {
                return std::nullopt;
            }
            return static_cast<std::uint32_t>(read.Immediate);
        }

        bool shiftsByCount(const CoverSource& source, std::uint32_t index)
        {
            return shiftsByRegister(source, index) && countSlot(source, index).has_value();
        }

        bool shiftsByLowBits(const CoverSource& source, std::uint32_t index)
        {
            return shiftsByRegister(source, index) && countedBy(source, index) != NoOperation;
        }

        // Of Form::ReadsInstead: the value shifted, and the i32 the count is of.
        std::uint32_t countInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            values = { source.Code.Operations[index].Operands[0], countedBy(source, index), NoOperation };
            return 2;
        }

        // By Instruction, of 32 bits, by the i32 the count is of, countedBy: no byte of it
        // made, nor masked.
        template <Code Instruction>
        void expandShiftByLowBits(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Instruction), HalfWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target), virtualOperand(target.RegisterOf[countedBy(source, index)], Access::Read) }, index);
        }

        // By CL where the count's slot is resident, ECX's home, the shift by CL of a copy
        // of operand 0; else by Fallback, of the slot read from its home in the context.
        template <Code Instruction, Code Fallback>
        void expandShiftByCount(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Slot& slot = source.Code.Layout->slot(*countSlot(source, index));
            const std::uint32_t result = define(source, index, target);
            if (residentOf(source, slot, target, false, index) == CountRegister)
            {
                target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
                target.Out.host(codeOf(Instruction), HalfWidth, { virtualOperand(result, Access::ReadWrite), hostOperand(CountRegister, Access::Read) }, index);
                return;
            }
            const std::uint32_t count = target.Out.add(bil::Type::I32);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(count, Access::Write), memoryOperand(homeOf(source, slot, target, false, index), Access::Read) }, index);
            target.Out.host(codeOf(Fallback), HalfWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target), virtualOperand(count, Access::Read) }, index);
        }

        // To an i32: a mov of the low 32 bits, which clears the rest.
        void expandTruncateHalf(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // To an i8 or an i16: movzx of its bits.
        void expandTruncateNarrow(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(source.Code.Operations[index].DataType));
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::MovZeroExtend), width, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // To an i1: the low bit.
        void expandTruncateBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(1) }, index);
        }

        // The field shifted down to bit 0. One that ends where its value's type does has
        // only zeros above it; another is shifted up first, to the top of the bits the
        // value is computed in, which drops what is above it.
        void expandExtract(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const bil::Type from = operandType(source, index, 0);
            const std::uint8_t width = computedWidth(from);
            const auto offset = static_cast<unsigned>(operation.Immediate);
            const unsigned bits = operation.Auxiliary;
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            if (offset + bits == bil::bitWidth(from))
            {
                shift(target.Out, Code::ShiftRight, width, result, offset, index);
                return;
            }
            shift(target.Out, Code::ShiftLeft, width, result, width - offset - bits, index);
            shift(target.Out, Code::ShiftRight, width, result, width - bits, index);
        }

        // Whether it takes a value's low 8 or 16 bits, or an i64's low 32.
        bool extractsLow(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned bits = operation.Auxiliary;
            const bil::Type from = operandType(source, index, 0);
            return bil::isIn(from, bil::IntegerTypeMask) && operation.Immediate == 0 && (bits == 8 || bits == 16 || (bits == 32 && from == bil::Type::I64));
        }

        // movzx of the bits, or a mov of the low 32, which clears the rest.
        void expandExtractLow(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto bits = static_cast<std::uint8_t>(source.Code.Operations[index].Auxiliary);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(bits == HalfWidth ? Code::Mov : Code::MovZeroExtend), bits, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target) }, index);
        }

        // Whether it replaces a value's low 8 or 16 bits, which a mov of that width writes
        // alone.
        bool insertsLow(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const unsigned bits = operation.Auxiliary;
            return bil::isIn(operation.DataType, bil::IntegerTypeMask) && operation.Immediate == 0 && (bits == 8 || bits == 16) && bits < bil::bitWidth(operation.DataType);
        }

        // The insert of the low 8 or 16 bits of a value that puts there the operation at
        // index on those bits, which it extracts: not, neg, and, or, xor, add or sub,
        // with a constant or a value of their type. The operation computes the value with
        // its low bits so, in place, where all that reads it reads only its type's bits:
        // the insert, a flagsof, an and with a constant, which clears those above, a
        // store of it, or another insert. NoFold where there is none.
        std::uint32_t lowInsertOf(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& operation = operations[index];
            const bool unary = operation.Code == bil::Opcode::Not;
            const bool binary = operation.Code == bil::Opcode::And || operation.Code == bil::Opcode::Or || operation.Code == bil::Opcode::Xor || operation.Code == bil::Opcode::Add || operation.Code == bil::Opcode::Sub;
            const bool negated = operation.Code == bil::Opcode::Sub && isZero(source, operation.Operands[0]);
            const bil::Operation& extracted = operations[operation.Operands[negated ? 1 : 0]];
            const unsigned bits = bil::bitWidth(operation.DataType);
            if ((!unary && !binary) || (bits != 8 && bits != 16) || extracted.Code != bil::Opcode::Extract || extracted.Immediate != 0 || extracted.Auxiliary != bits || operations[extracted.Operands[0]].DataType != bil::Type::I32)
            {
                return Demand::NoFold;
            }
            std::uint32_t found = Demand::NoFold;
            for (std::uint32_t later = index + 1; later < operations.size(); later++)
            {
                const bil::Operation& user = operations[later];
                for (std::uint32_t operand = 0; operand < bil::operandCount(user); operand++)
                {
                    if (user.Operands[operand] != index)
                    {
                        continue;
                    }
                    const bool inserted = user.Code == bil::Opcode::Insert && operand == 1 && user.Immediate == 0 && user.Auxiliary == bits;
                    if (inserted && found == Demand::NoFold && user.Operands[0] == extracted.Operands[0] && user.DataType == bil::Type::I32)
                    {
                        found = later;
                        continue;
                    }
                    const bool flags = user.Code == bil::Opcode::FlagsOf;
                    const bool masked = user.Code == bil::Opcode::And && operations[user.Operands[1 - operand]].Code == bil::Opcode::Const;
                    const bool stored = user.Code == bil::Opcode::Store && operand == 1;
                    if (!flags && !masked && !stored && !inserted)
                    {
                        return Demand::NoFold;
                    }
                }
            }
            return found;
        }

        bool computesInLow(const CoverSource& source, std::uint32_t index)
        {
            return lowInsertOf(source, index) != Demand::NoFold;
        }

        // Whether the insert is one the operation it puts computes, lowInsertOf's.
        bool insertsComputed(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& insert = source.Code.Operations[index];
            return insert.Code == bil::Opcode::Insert && lowInsertOf(source, insert.Operands[1]) == index;
        }

        // The register of the operation it puts, which holds the value whole.
        void expandInsertComputed(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            target.RegisterOf[index] = target.RegisterOf[source.Code.Operations[index].Operands[1]];
        }

        // Operand 1 where the operation reads none of it: a constant its instruction holds,
        // or the bits extracted, of a register with itself or negated, which are its own.
        std::uint8_t lowImmediates(const CoverSource& source, std::uint32_t index)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const bool extracted = operation.Operands[1] == operation.Operands[0] || isZero(source, operation.Operands[0]);
            return extracted ? SecondImmediate : binaryImmediates(source, index);
        }

        // The insert's value, in an i32's register: a copy of the value the bits are
        // extracted from, the operation in its low bits; a register with itself is that
        // register. The flagsof of the operation the instruction leaves is its flags.
        void expandInLow(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const bool negated = operation.Code == bil::Opcode::Sub && isZero(source, operation.Operands[0]);
            const bil::Operation& extracted = source.Code.Operations[operation.Operands[negated ? 1 : 0]];
            const auto bits = static_cast<std::uint8_t>(bil::bitWidth(operation.DataType));
            const std::uint32_t result = target.Out.add(bil::Type::I32);
            target.RegisterOf[index] = result;
            target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(target.RegisterOf[extracted.Operands[0]], Access::Read), index);
            const Operand low = virtualOperand(result, Access::ReadWrite);
            Code instruction = Code::Add;
            switch (operation.Code)
            {
            case bil::Opcode::Not:
                target.Out.host(codeOf(Code::Not), bits, { low }, index);
                return;
            case bil::Opcode::And:
                instruction = Code::And;
                break;
            case bil::Opcode::Or:
                instruction = Code::Or;
                break;
            case bil::Opcode::Xor:
                instruction = Code::Xor;
                break;
            case bil::Opcode::Sub:
                instruction = negated ? Code::Neg : Code::Sub;
                break;
            default:
                break;
            }
            const std::optional<FlagsFusion> fused = target.Fuses ? fusedFlags(source, index, instruction, target) : std::nullopt;
            const std::uint32_t flags = fused && fused->Instruction == instruction ? fusedRegister(*fused, target) : target.Out.flags();
            if (negated)
            {
                target.Out.leaving(flags, codeOf(Code::Neg), bits, { low }, index);
                return;
            }
            const bool itself = operation.Operands[1] == operation.Operands[0];
            target.Out.leaving(flags, codeOf(instruction), bits, { low, itself ? virtualOperand(result, Access::Read) : readOf(source, index, 1, bits, target) }, index);
        }

        // A constant part is the mov's immediate, and a part loaded its memory operand.
        void expandInsertLow(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const auto bits = static_cast<std::uint8_t>(source.Code.Operations[index].Auxiliary);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            const std::uint32_t load = target.Wanted.Loads[index];
            if (load != Demand::NoFold)
            {
                const Memory memory = accessedMemory(source, load, static_cast<std::uint8_t>(bits / 8), target);
                target.Out.host(codeOf(Code::MovMerge), bits, { virtualOperand(result, Access::ReadWrite), memoryOperand(memory, Access::Read) }, index, landingOf(target));
                return;
            }
            // Of 8 bits, a condition the flags hold that has no register: setcc, which
            // writes its truth there, 0 or 1, as the insert does.
            if (const std::uint32_t value = source.Code.Operations[index].Operands[1]; bits == ByteWidth && target.RegisterOf[value] == NoRegister && !narrowedAt(index, target))
            {
                if (const FlagRead held = heldOf(source, index, 1, target); held.Flags != NoRegister)
                {
                    target.Out.conditional(codeOf(Code::Set), held.Condition, ByteWidth, { virtualOperand(result, Access::ReadWrite) }, index, held.Flags);
                    return;
                }
            }
            target.Out.host(codeOf(Code::MovMerge), bits, { virtualOperand(result, Access::ReadWrite), readOf(source, index, 1, bits, target) }, index);
        }

        // An insert of 8 bits at bit 0, which may be of a condition the flags hold.
        bool insertsByte(const CoverSource& source, std::uint32_t index)
        {
            return insertsLow(source, index) && source.Code.Operations[index].Auxiliary == ByteWidth;
        }

        std::uint8_t insertLowImmediates(const CoverSource& source, std::uint32_t index)
        {
            return immediateAt(source, index, 1, source.Code.Operations[index].Auxiliary) ? SecondImmediate : std::uint8_t{ 0 };
        }

        // The value with the field's bits cleared, and the part's low bits, alone at the
        // field's place in a register of their own, ored in. The mask that clears is an
        // immediate where and takes it: 32 bits, sign-extended.
        void expandInsert(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const bil::Type type = operation.DataType;
            const std::uint8_t width = computedWidth(type);
            const auto offset = static_cast<unsigned>(operation.Immediate);
            const unsigned bits = operation.Auxiliary;
            const std::uint64_t others = ~(lowBits(bits) << offset) & lowBits(width);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            const auto extended = static_cast<std::int64_t>(static_cast<std::int32_t>(others));
            if (width == HalfWidth || static_cast<std::uint64_t>(extended) == others)
            {
                target.Out.host(codeOf(Code::And), width, { virtualOperand(result, Access::ReadWrite), immediateOperand(static_cast<std::int64_t>(others)) }, index);
            }
            else
            {
                const std::uint32_t mask = target.Out.add(bil::Type::I64);
                target.Out.host(codeOf(Code::Mov), FullWidth, { virtualOperand(mask, Access::Write), immediateOperand(static_cast<std::int64_t>(others)) }, index);
                target.Out.host(codeOf(Code::And), width, { virtualOperand(result, Access::ReadWrite), virtualOperand(mask, Access::Read) }, index);
            }
            // The part, in the bits the result is computed in: a wider one's low 32.
            const std::uint32_t part = target.Out.add(type);
            if (bil::bitWidth(operandType(source, index, 1)) > width)
            {
                target.Out.host(codeOf(Code::Mov), HalfWidth, { virtualOperand(part, Access::Write), operandOf(source, index, 1, target) }, index);
            }
            else
            {
                target.Out.copy(virtualOperand(part, Access::Write), operandOf(source, index, 1, target), index);
            }
            shift(target.Out, Code::ShiftLeft, width, part, width - bits, index);
            shift(target.Out, Code::ShiftRight, width, part, width - bits - offset, index);
            target.Out.host(codeOf(Code::Or), width, { virtualOperand(result, Access::ReadWrite), virtualOperand(part, Access::Read) }, index);
        }

        // Goes on at a new label where the i1 operand 0 is clear, and at the next
        // instruction where it is set: by the flags it is in, read for where it is clear,
        // or with it in none, by a test of it. The host's flags are not the guest's here:
        // those are in the context, where the boundary has them within the block.
        std::uint32_t jumpWhereClear(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t clear = target.Out.label();
            FlagRead read = heldOf(source, index, 0, target);
            if (read.Flags == NoRegister)
            {
                const Operand condition = operandOf(source, index, 0, target);
                target.Out.host(codeOf(Code::Test), HalfWidth, { condition, condition }, index);
                read.Condition = conditionOf(Condition::Equal);
            }
            else
            {
                read = clearOf(read);
            }
            target.Out.conditional(codeOf(Code::JumpIf), read.Condition, NoWidth, { labelOperand(clear) }, index, read.Flags);
            return clear;
        }

        // The linked exit for where the branch is taken, and after the label the jump
        // goes to, the one for where it is not.
        void expandBranch(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const std::uint32_t notTaken = jumpWhereClear(source, index, target);
            exitLinked(source, index, target, static_cast<Address>(operation.Immediate));
            target.Out.bind(notTaken);
            exitLinked(source, index, target, operation.Auxiliary);
        }

        // The linked exit, jumped over where the condition is clear: the block goes on.
        void expandExitIf(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t stays = jumpWhereClear(source, index, target);
            exitLinked(source, index, target, static_cast<Address>(source.Code.Operations[index].Immediate));
            target.Out.bind(stays);
        }

        // The exit that stops the thread with the operation's fault, jumped over where the
        // condition is clear.
        void expandFaultIf(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const std::uint32_t goesOn = jumpWhereClear(source, index, target);
            exitStopping(source, index, target, StopReason::Fault, static_cast<FaultKind>(source.Code.Operations[index].Immediate));
            target.Out.bind(goesOn);
        }

        // Whether it rounds an f64 to an integer by a constant mode, where the processor
        // has roundsd.
        bool roundsDoubleBy(const CoverSource& source, std::uint32_t index)
        {
            static const bool Rounds = HostFeatures::detect().SSE41;
            const bil::Operation& operation = source.Code.Operations[index];
            return Rounds && operation.DataType == bil::Type::F64 && source.Code.Operations[operation.Operands[1]].Code == bil::Opcode::Const;
        }

        // roundsd by the mode, whose order is FRound's: to nearest even, down, up, toward
        // zero; and that keeps MXCSR's precision flag, the guest's, as the x87 would.
        void expandRoundDouble(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            constexpr std::uint64_t KeepsPrecisionFlag = 0x8;
            const bil::Operation& operation = source.Code.Operations[index];
            const std::uint64_t mode = source.Code.Operations[operation.Operands[1]].Immediate & 3;
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::RoundDouble), VectorWidth, { virtualOperand(result, Access::Write), operandOf(source, index, 0, target), immediateOperand(static_cast<std::int64_t>(mode | KeepsPrecisionFlag)) }, index);
        }

        // The array the operation indexes, where its slots are f64s a count that is a power
        // of two of bytes apart, and as many: the index is reduced by an and, and made an
        // offset by a shift. None otherwise.
        const bil::SlotArray* floatArrayOf(const CoverSource& source, std::uint32_t index)
        {
            const bil::SlotArray* array = source.Code.Layout->arrayAt(static_cast<std::uint32_t>(source.Code.Operations[index].Immediate));
            if (array == nullptr)
            {
                return nullptr;
            }
            const bil::Type type = source.Code.Layout->slot(array->First).DataType;
            const bool taken = type == bil::Type::F64 && std::has_single_bit(array->Length) && std::has_single_bit(array->Stride);
            return taken ? array : nullptr;
        }

        bool accessesFloatArray(const CoverSource& source, std::uint32_t index)
        {
            return floatArrayOf(source, index) != nullptr;
        }

        // The value, operand 0, where it is a constant the mov holds in the slot's width,
        // to a slot the host keeps in no register: one it may keep there takes it from
        // the constant's register, which the readers of the value it then holds share.
        std::uint8_t setStateImmediates(const CoverSource& source, std::uint32_t index)
        {
            const bil::Slot& slot = slotOf(source, index);
            for (const Home& home : source.Target.Homes)
            {
                if (home.Offset == slot.Home.Offset && home.Size == sizeOf(slot))
                {
                    return 0;
                }
            }
            return immediateAt(source, index, 0, bil::bitWidth(slot.DataType)) ? FirstImmediate : std::uint8_t{ 0 };
        }

        // The index, operand 0, where it is a constant: the form reads no register for it.
        std::uint8_t arrayImmediates(const CoverSource& source, std::uint32_t index)
        {
            return source.Code.Operations[source.Code.Operations[index].Operands[0]].Code == bil::Opcode::Const ? FirstImmediate : std::uint8_t{ 0 };
        }

        // The most an address's index is shifted by: times 8.
        constexpr std::uint8_t MaxScale = 3;

        // Whether the and leaves no bit set at length or above: one of its operands a
        // constant below it.
        bool reducesTo(const CoverSource& source, const bil::Operation& masked, std::uint32_t length)
        {
            for (std::uint32_t i = 0; i < 2; i++)
            {
                const bil::Operation& operand = source.Code.Operations[masked.Operands[i]];
                if (operand.Code == bil::Opcode::Const && static_cast<std::uint32_t>(operand.Immediate) < length)
                {
                    return true;
                }
            }
            return false;
        }

        // The f64 of the array that the index, operand 0, numbers, modulo the
        // array's length: in the context at a constant's offset; or indexed from the
        // context by the index, reduced, where its stride is one an address scales by;
        // or at the address made of the index, reduced and shifted to an offset, and the
        // context's.
        Memory floatElement(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::SlotArray& array = *floatArrayOf(source, index);
            constexpr std::uint8_t size = 8;
            const auto first = static_cast<std::int32_t>(source.Code.Layout->slot(array.First).Home.Offset);
            const bil::Operation& at = source.Code.Operations[source.Code.Operations[index].Operands[0]];
            if (at.Code == bil::Opcode::Const)
            {
                const auto element = static_cast<std::uint32_t>(at.Immediate) % array.Length;
                return hostMemory(source.Target.Context, first + static_cast<std::int32_t>(element * array.Stride), size);
            }
            const auto scale = static_cast<std::uint8_t>(std::countr_zero(array.Stride));
            if (scale <= MaxScale)
            {
                // Indexed from the context by the index as it is where an and of 32 bits
                // made it, which cleared the rest of its register, and of no more bits
                // than the length's: reduced already.
                const bool reduced = at.Code == bil::Opcode::And && at.DataType == bil::Type::I32 && target.RegisterOf[source.Code.Operations[index].Operands[0]] != NoRegister && reducesTo(source, at, array.Length);
                if (reduced)
                {
                    return indexedMemory(source.Target.Context, target.RegisterOf[source.Code.Operations[index].Operands[0]], scale, first, size);
                }
                const std::uint32_t element = target.Out.add(bil::Type::I64);
                target.Out.copy(virtualOperand(element, Access::Write), operandOf(source, index, 0, target), index);
                target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(element, Access::ReadWrite), immediateOperand(array.Length - 1) }, index);
                return indexedMemory(source.Target.Context, element, scale, first, size);
            }
            const std::uint32_t address = target.Out.add(bil::Type::I64);
            target.Out.copy(virtualOperand(address, Access::Write), operandOf(source, index, 0, target), index);
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(address, Access::ReadWrite), immediateOperand(array.Length - 1) }, index);
            target.Out.host(codeOf(Code::ShiftLeft), HalfWidth, { virtualOperand(address, Access::ReadWrite), immediateOperand(scale) }, index);
            target.Out.host(codeOf(Code::Add), FullWidth, { virtualOperand(address, Access::ReadWrite), hostOperand(source.Target.Context, Access::Read) }, index);
            return virtualMemory(address, first, size);
        }

        // movsd of an f64's 8 bytes.
        void expandGetFloatAt(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const Memory element = floatElement(source, index, target);
            const std::uint32_t result = define(source, index, target);
            target.Out.host(codeOf(Code::LoadDouble), FullWidth, { virtualOperand(result, Access::Write), memoryOperand(element, Access::Read) }, index);
        }

        void expandSetFloatAt(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const Memory element = floatElement(source, index, target);
            target.Out.host(codeOf(Code::StoreDouble), FullWidth, { memoryOperand(element, Access::Write), operandOf(source, index, 1, target) }, index);
        }

        // Of a flagsfrom: the two floats, f32s or f64s, whose comparison it is the flags
        // of, as ucomiss and ucomisd leave them: of bits zero but CF, PF and ZF, each
        // inserted, an i1 or one zero extended, PF the two's unordered comparison, ZF their equality or that, and CF
        // the first less than the second or that; OF, SF and AF clear. Compared is false
        // where it is no such flagsfrom.
        struct Comparison
        {
            bool Compared = false;
            std::uint32_t First = 0;
            std::uint32_t Second = 0;
        };

        Comparison comparisonOf(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            // CF's, PF's and ZF's, by their bits.
            constexpr std::array<std::uint64_t, 3> FlagBitTable = { 0, 2, 6 };
            std::array<std::uint32_t, 3> inserted = { NoOperation, NoOperation, NoOperation };
            std::uint32_t value = operations[index].Operands[0];
            for (std::size_t step = 0; step <= FlagBitTable.size(); step++)
            {
                const bil::Operation& insert = operations[value];
                if (insert.Code == bil::Opcode::Const)
                {
                    if (insert.Immediate != 0 || std::ranges::find(inserted, NoOperation) != inserted.end())
                    {
                        return {};
                    }
                    break;
                }
                const auto bit = std::ranges::find(FlagBitTable, insert.Immediate);
                if (insert.Code != bil::Opcode::Insert || insert.Auxiliary != 1 || bit == FlagBitTable.end())
                {
                    return {};
                }
                std::uint32_t& slot = inserted[static_cast<std::size_t>(bit - FlagBitTable.begin())];
                if (slot != NoOperation)
                {
                    return {};
                }
                // The bit, widened to the insert's type.
                slot = insert.Operands[1];
                const bil::Operation& widened = operations[slot];
                if (widened.Code == bil::Opcode::ZeroExtend && operations[widened.Operands[0]].DataType == bil::Type::I1)
                {
                    slot = widened.Operands[0];
                }
                value = insert.Operands[0];
            }
            if (operations[value].Code != bil::Opcode::Const)
            {
                return {};
            }
            const bil::Operation& unordered = operations[inserted[1]];
            if (unordered.Code != bil::Opcode::FCmpUnordered)
            {
                return {};
            }
            const std::uint32_t first = unordered.Operands[0];
            const std::uint32_t second = unordered.Operands[1];
            const bil::Type type = operations[first].DataType;
            if (type != bil::Type::F32 && type != bil::Type::F64)
            {
                return {};
            }
            // The comparison by code of the two, or their unordered comparison.
            const auto orUnordered = [&](std::uint32_t either, bil::Opcode code)
            {
                const bil::Operation& operation = operations[either];
                for (std::uint32_t side = 0; operation.Code == bil::Opcode::Or && side < 2; side++)
                {
                    const bil::Operation& compared = operations[operation.Operands[1 - side]];
                    if (operation.Operands[side] == inserted[1] && compared.Code == code && compared.Operands[0] == first && compared.Operands[1] == second)
                    {
                        return true;
                    }
                }
                return false;
            };
            if (!orUnordered(inserted[2], bil::Opcode::FCmpEqual) || !orUnordered(inserted[0], bil::Opcode::FCmpLess))
            {
                return {};
            }
            return { .Compared = true, .First = first, .Second = second };
        }

        bool comparesInFlags(const CoverSource& source, std::uint32_t index)
        {
            return comparisonOf(source, index).Compared;
        }

        // Of Form::ReadsInstead: the two compared.
        std::uint32_t comparisonInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            const Comparison comparison = comparisonOf(source, index);
            values = { comparison.First, comparison.Second, NoOperation };
            return 2;
        }

        // ucomiss or ucomisd of the two, which leaves the flags the flagsfrom makes.
        void expandComparisonFlags(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const Comparison comparison = comparisonOf(source, index);
            const bool single = source.Code.Operations[comparison.First].DataType == bil::Type::F32;
            const std::uint32_t flags = define(source, index, target);
            target.Out.leaving(flags, codeOf(single ? Code::CompareSingles : Code::CompareDoubles), VectorWidth, { virtualOperand(target.RegisterOf[comparison.First], Access::Read), virtualOperand(target.RegisterOf[comparison.Second], Access::Read) }, index);
        }

        constexpr Form BitcastFormTable[] = { { "movd, movq", OneInstruction, &movesBits, &expandMoveBits } };
        constexpr Form RoundPrecisionFormTable[] = { { "movq, bt, adc, and, test, cmovz, movq", SevenInstructions, &roundsPrecision, &expandRoundPrecision } };

        constexpr Form ConstantFormTable[] = {
            { "mov immediate", OneInstruction, &computes<bil::BitTypeMask>, &expandConstant },
            { "pxor", OneInstruction, &makesZeroVector, &expandZeroVector },
            { "pxor", OneInstruction, &makesScalarZero, &expandZeroVector },
            { "mov, movq", TwoInstructions, &makesScalarConstant, &expandScalarConstant },
        };
        constexpr Form GetStateFormTable[] = {
            { "mov from home", OneInstruction, &accessesInteger, &expandGetState },
            { "test of home's bit", TwoInstructions, &accessesBit, &expandTestStateBit, NoConditionRead, ConditionLeft::Own },
            { "bit from home", ThreeInstructions, &accessesBit, &expandGetStateBit },
            { "vector from home", OneInstruction, &accessesVector, &expandGetStateVector },
            { "status flags", OneInstruction, &accessesStatus, &expandGetStatus },
        };
        constexpr Form ExtractLaneFormTable[] = {
            { "copy, pshufd", OneInstruction, &takesSingleLane, &expandExtractSingle },
            { "pshufd, movd", TwoInstructions, &takesLanes<bil::LaneFormat::I32x4>, &expandExtractInteger<WordMove, WordPicks> },
            { "pshufd, movq", TwoInstructions, &takesLanes<bil::LaneFormat::I64x2>, &expandExtractInteger<QuadwordMove, QuadwordPicks> },
            { "pextrw", OneInstruction, &takesLanes<bil::LaneFormat::I16x8>, &expandExtractWord }
        };
        // Of another lane, the handler's still.
        constexpr Form InsertLaneFormTable[] = {
            { .Name = "computed in the lowest lane", .Cost = 0, .Matches = &insertsComputedLane, .Expand = &expandInsertComputedLane },
            { .Name = "movss from guest", .Cost = OneInstruction, .Matches = &insertsLoadedLane<bil::LaneFormat::I32x4>, .Expand = &expandInsertLoadedLane<WordMove, Code::LoadSingle>, .ImmediatesRead = &insertImmediates, .FoldsLoad = SecondOperand },
            { .Name = "movsd from guest", .Cost = OneInstruction, .Matches = &insertsLoadedLane<bil::LaneFormat::I64x2>, .Expand = &expandInsertLoadedLane<QuadwordMove, Code::LoadDouble>, .ImmediatesRead = &insertImmediates, .FoldsLoad = SecondOperand },
            { "movss", TwoInstructions, &insertsLowSingle, &expandInsertLowSingle },
            { "movd, movss", ThreeInstructions, &insertsLane<bil::LaneFormat::I32x4, 0>, &expandInsertLowInteger<WordMove, Code::MoveLowSingle>, NoConditionRead, ConditionLeft::None, &insertImmediates },
            { "movq, movsd", ThreeInstructions, &insertsLane<bil::LaneFormat::I64x2, 0>, &expandInsertLowInteger<QuadwordMove, Code::MoveLowDouble>, NoConditionRead, ConditionLeft::None, &insertImmediates },
            { "movq, punpcklqdq", ThreeInstructions, &insertsLane<bil::LaneFormat::I64x2, 1>, &expandInsertHighQuadword },
            { "pinsrw", TwoInstructions, &takesLanes<bil::LaneFormat::I16x8>, &expandInsertWord }
        };
        constexpr Form FAddFormTable[] = {
            { .Name = "addss", .Cost = TwoInstructions, .Matches = &roundsSingle<2>, .Expand = &expandRoundedBinary<Code::AddSingle>, .Unread = 4, .FoldsLoad = SecondOperand },
            { .Name = "addsd", .Cost = TwoInstructions, .Matches = &roundsDouble<2>, .Expand = &expandRoundedBinary<Code::AddDouble>, .Unread = 4, .FoldsLoad = SecondOperand },
        };
        constexpr Form FSubFormTable[] = {
            { .Name = "subss", .Cost = TwoInstructions, .Matches = &roundsSingle<2>, .Expand = &expandRoundedBinary<Code::SubtractSingle>, .Unread = 4, .FoldsLoad = SecondOperand },
            { .Name = "subsd", .Cost = TwoInstructions, .Matches = &roundsDouble<2>, .Expand = &expandRoundedBinary<Code::SubtractDouble>, .Unread = 4, .FoldsLoad = SecondOperand },
        };
        constexpr Form FMulFormTable[] = {
            { .Name = "mulss", .Cost = TwoInstructions, .Matches = &roundsSingle<2>, .Expand = &expandRoundedBinary<Code::MultiplySingle>, .Unread = 4, .FoldsLoad = SecondOperand },
            { .Name = "mulsd", .Cost = TwoInstructions, .Matches = &roundsDouble<2>, .Expand = &expandRoundedBinary<Code::MultiplyDouble>, .Unread = 4, .FoldsLoad = SecondOperand },
        };
        constexpr Form FDivFormTable[] = {
            { .Name = "divss", .Cost = TwoInstructions, .Matches = &roundsSingle<2>, .Expand = &expandRoundedBinary<Code::DivideSingle>, .Unread = 4, .FoldsLoad = SecondOperand },
            { .Name = "divsd", .Cost = TwoInstructions, .Matches = &roundsDouble<2>, .Expand = &expandRoundedBinary<Code::DivideDouble>, .Unread = 4, .FoldsLoad = SecondOperand },
        };
        constexpr Form FSqrtFormTable[] = {
            { .Name = "sqrtss", .Cost = OneInstruction, .Matches = &roundsSingle<1>, .Expand = &expandSquareRoot<Code::SquareRootSingle>, .Unread = 2 },
            { .Name = "sqrtsd", .Cost = OneInstruction, .Matches = &roundsDouble<1>, .Expand = &expandSquareRoot<Code::SquareRootDouble>, .Unread = 2 },
        };
        constexpr Form FRecipFormTable[] = { { .Name = "rcpss", .Cost = OneInstruction, .Matches = &computes<bil::maskOf(bil::Type::F32)>, .Expand = &expandEstimate<Code::ReciprocalSingle>, .Vendor = true } };
        constexpr Form FRSqrtFormTable[] = { { .Name = "rsqrtss", .Cost = OneInstruction, .Matches = &computes<bil::maskOf(bil::Type::F32)>, .Expand = &expandEstimate<Code::ReciprocalSquareRootSingle>, .Vendor = true } };
        constexpr Form FMinFormTable[] = { { "minss", TwoInstructions, &computes<bil::maskOf(bil::Type::F32)>, &expandVectorBinary<Code::MinimumSingle> } };
        constexpr Form FMaxFormTable[] = { { "maxss", TwoInstructions, &computes<bil::maskOf(bil::Type::F32)>, &expandVectorBinary<Code::MaximumSingle> } };
        constexpr Form VFAddFormTable[] = { { .Name = "addps", .Cost = TwoInstructions, .Matches = &roundsSingleLanes<2>, .Expand = &expandRoundedBinary<Code::AddSingleLanes>, .Unread = 4, .FoldsLoad = SecondOperand } };
        constexpr Form VFSubFormTable[] = { { .Name = "subps", .Cost = TwoInstructions, .Matches = &roundsSingleLanes<2>, .Expand = &expandRoundedBinary<Code::SubtractSingleLanes>, .Unread = 4, .FoldsLoad = SecondOperand } };
        constexpr Form VFMulFormTable[] = { { .Name = "mulps", .Cost = TwoInstructions, .Matches = &roundsSingleLanes<2>, .Expand = &expandRoundedBinary<Code::MultiplySingleLanes>, .Unread = 4, .FoldsLoad = SecondOperand } };
        constexpr Form VFDivFormTable[] = { { .Name = "divps", .Cost = TwoInstructions, .Matches = &roundsSingleLanes<2>, .Expand = &expandRoundedBinary<Code::DivideSingleLanes>, .Unread = 4, .FoldsLoad = SecondOperand } };
        constexpr Form VFSqrtFormTable[] = { { .Name = "sqrtps", .Cost = OneInstruction, .Matches = &roundsSingleLanes<1>, .Expand = &expandSquareRoot<Code::SquareRootSingleLanes>, .Unread = 2 } };
        constexpr Form VRecipFormTable[] = { { .Name = "rcpps", .Cost = OneInstruction, .Matches = &takesSingleLane, .Expand = &expandEstimate<Code::ReciprocalSingleLanes>, .Vendor = true } };
        constexpr Form VRSqrtFormTable[] = { { .Name = "rsqrtps", .Cost = OneInstruction, .Matches = &takesSingleLane, .Expand = &expandEstimate<Code::ReciprocalSquareRootSingleLanes>, .Vendor = true } };
        // Integer lanes by SSE2's instructions, which MMX's operations lift to: only the
        // lanes amd64 has an instruction for before SSE4.1, the handler's otherwise.
        constexpr bil::LaneFormat ByteLanes = bil::LaneFormat::I8x16;
        constexpr bil::LaneFormat WordLanes = bil::LaneFormat::I16x8;
        constexpr bil::LaneFormat DoublewordLanes = bil::LaneFormat::I32x4;
        constexpr bil::LaneFormat QuadwordLanes = bil::LaneFormat::I64x2;
        constexpr Form VMinFormTable[] = {
            { .Name = "minps", .Cost = TwoInstructions, .Matches = &takesSingleLane, .Expand = &expandVectorBinary<Code::MinimumSingleLanes>, .FoldsLoad = SecondOperand },
            { .Name = "pminsw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::MinimumWords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VMaxFormTable[] = {
            { .Name = "maxps", .Cost = TwoInstructions, .Matches = &takesSingleLane, .Expand = &expandVectorBinary<Code::MaximumSingleLanes>, .FoldsLoad = SecondOperand },
            { .Name = "pmaxsw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::MaximumWords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VMinUnsignedFormTable[] = { { .Name = "pminub", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::MinimumBytesUnsigned>, .FoldsLoad = SecondOperand } };
        constexpr Form VMaxUnsignedFormTable[] = { { .Name = "pmaxub", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::MaximumBytesUnsigned>, .FoldsLoad = SecondOperand } };
        constexpr Form VAddFormTable[] = {
            { .Name = "paddb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::AddBytes>, .FoldsLoad = SecondOperand },
            { .Name = "paddw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::AddWords>, .FoldsLoad = SecondOperand },
            { .Name = "paddd", .Cost = TwoInstructions, .Matches = &takesLanes<DoublewordLanes>, .Expand = &expandVectorBinary<Code::AddDoublewords>, .FoldsLoad = SecondOperand },
            { .Name = "paddq", .Cost = TwoInstructions, .Matches = &takesLanes<QuadwordLanes>, .Expand = &expandVectorBinary<Code::AddQuadwords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VSubFormTable[] = {
            { .Name = "psubb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::SubtractBytes>, .FoldsLoad = SecondOperand },
            { .Name = "psubw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::SubtractWords>, .FoldsLoad = SecondOperand },
            { .Name = "psubd", .Cost = TwoInstructions, .Matches = &takesLanes<DoublewordLanes>, .Expand = &expandVectorBinary<Code::SubtractDoublewords>, .FoldsLoad = SecondOperand },
            { .Name = "psubq", .Cost = TwoInstructions, .Matches = &takesLanes<QuadwordLanes>, .Expand = &expandVectorBinary<Code::SubtractQuadwords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VMulFormTable[] = { { .Name = "pmullw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::MultiplyWordsLow>, .FoldsLoad = SecondOperand } };
        constexpr Form VMulHighFormTable[] = { { .Name = "pmulhw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::MultiplyWordsHigh>, .FoldsLoad = SecondOperand } };
        constexpr Form VMulHighUnsignedFormTable[] = { { .Name = "pmulhuw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::MultiplyWordsHighUnsigned>, .FoldsLoad = SecondOperand } };
        constexpr Form VMulAddPairsFormTable[] = { { .Name = "pmaddwd", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::MultiplyAddWords>, .FoldsLoad = SecondOperand } };
        constexpr Form VAddSaturateFormTable[] = {
            { .Name = "paddsb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::AddBytesSaturated>, .FoldsLoad = SecondOperand },
            { .Name = "paddsw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::AddWordsSaturated>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VAddSaturateUnsignedFormTable[] = {
            { .Name = "paddusb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::AddBytesSaturatedUnsigned>, .FoldsLoad = SecondOperand },
            { .Name = "paddusw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::AddWordsSaturatedUnsigned>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VSubSaturateFormTable[] = {
            { .Name = "psubsb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::SubtractBytesSaturated>, .FoldsLoad = SecondOperand },
            { .Name = "psubsw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::SubtractWordsSaturated>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VSubSaturateUnsignedFormTable[] = {
            { .Name = "psubusb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::SubtractBytesSaturatedUnsigned>, .FoldsLoad = SecondOperand },
            { .Name = "psubusw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::SubtractWordsSaturatedUnsigned>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VAverageUnsignedFormTable[] = {
            { .Name = "pavgb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::AverageBytes>, .FoldsLoad = SecondOperand },
            { .Name = "pavgw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::AverageWords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VSumAbsoluteDifferencesFormTable[] = { { .Name = "psadbw", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::SumAbsoluteDifferences>, .FoldsLoad = SecondOperand } };
        constexpr Form VCmpEqualFormTable[] = {
            { .Name = "pcmpeqb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::CompareEqualBytes>, .FoldsLoad = SecondOperand },
            { .Name = "pcmpeqw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::CompareEqualWords>, .FoldsLoad = SecondOperand },
            { .Name = "pcmpeqd", .Cost = TwoInstructions, .Matches = &takesLanes<DoublewordLanes>, .Expand = &expandVectorBinary<Code::CompareEqualDoublewords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VCmpGreaterFormTable[] = {
            { .Name = "pcmpgtb", .Cost = TwoInstructions, .Matches = &takesLanes<ByteLanes>, .Expand = &expandVectorBinary<Code::CompareGreaterBytes>, .FoldsLoad = SecondOperand },
            { .Name = "pcmpgtw", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::CompareGreaterWords>, .FoldsLoad = SecondOperand },
            { .Name = "pcmpgtd", .Cost = TwoInstructions, .Matches = &takesLanes<DoublewordLanes>, .Expand = &expandVectorBinary<Code::CompareGreaterDoublewords>, .FoldsLoad = SecondOperand }
        };
        // By the lanes they narrow.
        constexpr Form VPackSignedFormTable[] = {
            { .Name = "packsswb", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::PackWordsSigned>, .FoldsLoad = SecondOperand },
            { .Name = "packssdw", .Cost = TwoInstructions, .Matches = &takesLanes<DoublewordLanes>, .Expand = &expandVectorBinary<Code::PackDoublewordsSigned>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VPackUnsignedFormTable[] = { { .Name = "packuswb", .Cost = TwoInstructions, .Matches = &takesLanes<WordLanes>, .Expand = &expandVectorBinary<Code::PackWordsUnsigned>, .FoldsLoad = SecondOperand } };
        // No bytes' shifts, and no quadwords' arithmetic one, before AVX-512.
        constexpr Form VShiftLeftFormTable[] = {
            { "movq, psllw", ThreeInstructions, &takesLanes<WordLanes>, &expandShiftLanes<Code::ShiftWordsLeft> },
            { "movq, pslld", ThreeInstructions, &takesLanes<DoublewordLanes>, &expandShiftLanes<Code::ShiftDoublewordsLeft> },
            { "movq, psllq", ThreeInstructions, &takesLanes<QuadwordLanes>, &expandShiftLanes<Code::ShiftQuadwordsLeft> }
        };
        constexpr Form VShiftRightFormTable[] = {
            { "movq, psrlw", ThreeInstructions, &takesLanes<WordLanes>, &expandShiftLanes<Code::ShiftWordsRight> },
            { "movq, psrld", ThreeInstructions, &takesLanes<DoublewordLanes>, &expandShiftLanes<Code::ShiftDoublewordsRight> },
            { "movq, psrlq", ThreeInstructions, &takesLanes<QuadwordLanes>, &expandShiftLanes<Code::ShiftQuadwordsRight> }
        };
        constexpr Form VShiftRightArithmeticFormTable[] = {
            { "movq, psraw", ThreeInstructions, &takesLanes<WordLanes>, &expandShiftLanes<Code::ShiftWordsRightArithmetic> },
            { "movq, psrad", ThreeInstructions, &takesLanes<DoublewordLanes>, &expandShiftLanes<Code::ShiftDoublewordsRightArithmetic> }
        };
        constexpr Form VIntToFloatFormTable[] = { { .Name = "cvtdq2ps", .Cost = OneInstruction, .Matches = &convertsLanesByControl, .Expand = &expandConvertLanes<Code::ConvertDoublewordsToSingles>, .Unread = 2 } };
        constexpr Form VFloatToIntFormTable[] = {
            { .Name = "cvttps2dq", .Cost = OneInstruction, .Matches = &truncatesLanes, .Expand = &expandTruncateLanes, .Unread = 2 },
            { .Name = "cvtps2dq", .Cost = OneInstruction, .Matches = &convertsLanesByControl, .Expand = &expandConvertLanes<Code::ConvertSinglesToDoublewords>, .Unread = 2 }
        };
        constexpr Form VFCmpFormTable[] = { { "cmpps", TwoInstructions, &takesSingleLane, &expandCompareSingleLanes } };
        constexpr Form VShuffleFormTable[] = {
            { "shufps", TwoInstructions, &shufflesSingleLanes, &expandShuffleSingleLanes },
            { "pshuflw", OneInstruction, &shufflesLowWords, &expandShuffleLowWords }
        };
        constexpr Form VUnpackLowFormTable[] = {
            { .Name = "unpcklps", .Cost = TwoInstructions, .Matches = &takesSingleLane, .Expand = &expandVectorBinary<Code::UnpackLowSingleLanes>, .FoldsLoad = SecondOperand },
            { .Name = "punpcklbw", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I8x16>, .Expand = &expandVectorBinary<Code::UnpackLowBytes>, .FoldsLoad = SecondOperand },
            { .Name = "punpcklwd", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I16x8>, .Expand = &expandVectorBinary<Code::UnpackLowWords>, .FoldsLoad = SecondOperand },
            { .Name = "punpckldq", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I32x4>, .Expand = &expandVectorBinary<Code::UnpackLowDoublewords>, .FoldsLoad = SecondOperand },
            { .Name = "punpcklqdq", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I64x2>, .Expand = &expandVectorBinary<Code::UnpackLowQuadwords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VUnpackHighFormTable[] = {
            { .Name = "unpckhps", .Cost = TwoInstructions, .Matches = &takesSingleLane, .Expand = &expandVectorBinary<Code::UnpackHighSingleLanes>, .FoldsLoad = SecondOperand },
            { .Name = "punpckhbw", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I8x16>, .Expand = &expandVectorBinary<Code::UnpackHighBytes>, .FoldsLoad = SecondOperand },
            { .Name = "punpckhwd", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I16x8>, .Expand = &expandVectorBinary<Code::UnpackHighWords>, .FoldsLoad = SecondOperand },
            { .Name = "punpckhdq", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I32x4>, .Expand = &expandVectorBinary<Code::UnpackHighDoublewords>, .FoldsLoad = SecondOperand },
            { .Name = "punpckhqdq", .Cost = TwoInstructions, .Matches = &takesLanes<bil::LaneFormat::I64x2>, .Expand = &expandVectorBinary<Code::UnpackHighQuadwords>, .FoldsLoad = SecondOperand }
        };
        constexpr Form SignMaskFormTable[] = { { "movmskps", OneInstruction, &takesSingleLane, &expandSignMaskSingleLanes } };
        constexpr Form VAndFormTable[] = { { .Name = "andps", .Cost = TwoInstructions, .Matches = &computes<bil::maskOf(bil::Type::V128)>, .Expand = &expandVectorBinary<Code::AndVector>, .FoldsLoad = SecondOperand } };
        constexpr Form VOrFormTable[] = { { .Name = "orps", .Cost = TwoInstructions, .Matches = &computes<bil::maskOf(bil::Type::V128)>, .Expand = &expandVectorBinary<Code::OrVector>, .FoldsLoad = SecondOperand } };
        constexpr Form VXorFormTable[] = {
            { .Name = "xorps of itself", .Cost = OneInstruction, .Matches = &xorsItself, .Expand = &expandZeroVector, .Unread = FirstOperand | SecondOperand },
            { .Name = "xorps", .Cost = TwoInstructions, .Matches = &computes<bil::maskOf(bil::Type::V128)>, .Expand = &expandVectorBinary<Code::XorVector>, .FoldsLoad = SecondOperand }
        };
        constexpr Form VAndNotFormTable[] = { { .Name = "andnps", .Cost = TwoInstructions, .Matches = &computes<bil::maskOf(bil::Type::V128)>, .Expand = &expandVectorBinary<Code::AndNotVector>, .FoldsLoad = SecondOperand } };
        constexpr Form IntToFloatFormTable[] = {
            { .Name = "cvtsi2ss", .Cost = OneInstruction, .Matches = &convertsToScalar<bil::Type::F32>, .Expand = &expandConvertToScalar<Code::ConvertToSingle>, .Unread = 2 },
            { .Name = "cvtsi2sd", .Cost = OneInstruction, .Matches = &convertsToScalar<bil::Type::F64>, .Expand = &expandConvertToScalar<Code::ConvertToDouble>, .Unread = 2 },
        };
        constexpr Form FloatToIntFormTable[] = {
            { "cvttss2si", OneInstruction, &truncatesScalar<bil::Type::F32>, &expandTruncateScalar<Code::TruncateSingle> },
            { "cvttsd2si", OneInstruction, &truncatesScalar<bil::Type::F64>, &expandTruncateScalar<Code::TruncateDouble> },
        };
        constexpr Form FNegFormTable[] = {
            { "mov, movq, xorps", FourInstructions, &computes<bil::maskOf(bil::Type::F64)>, &expandSignOfDouble<Code::XorVector, DoubleSign> },
        };
        constexpr Form FAbsFormTable[] = {
            { "mov, movq, andps", FourInstructions, &computes<bil::maskOf(bil::Type::F64)>, &expandSignOfDouble<Code::AndVector, ~DoubleSign> },
        };
        constexpr Form FConvertFormTable[] = {
            { .Name = "cvtss2sd", .Cost = OneInstruction, .Matches = &convertsScalar<bil::Type::F32, bil::Type::F64>, .Expand = &expandConvertScalar<Code::WidenSingle>, .Unread = 2, .FoldsLoad = FirstOperand },
            { .Name = "cvtsd2ss", .Cost = OneInstruction, .Matches = &convertsScalar<bil::Type::F64, bil::Type::F32>, .Expand = &expandConvertScalar<Code::NarrowDouble>, .Unread = 2, .FoldsLoad = FirstOperand },
        };
        constexpr Form FillMemoryFormTable[] = {
            { .Name = "rep stos", .Cost = SixInstructions, .Matches = &repeatsString, .Expand = &expandString<false, false>, .Advances = true },
            { .Name = "rep stos, downward where the bit is set", .Cost = FiveInstructions, .Matches = &repeatsDirected, .Expand = &expandString<false, true>, .ReadsInstead = &directedInstead, .Advances = true }
        };
        constexpr Form CopyMemoryFormTable[] = {
            { .Name = "rep movs", .Cost = SixInstructions, .Matches = &repeatsString, .Expand = &expandString<true, false>, .Advances = true },
            { .Name = "rep movs, downward where the bit is set", .Cost = FiveInstructions, .Matches = &repeatsDirected, .Expand = &expandString<true, true>, .ReadsInstead = &directedInstead, .Advances = true }
        };
        constexpr Form FRoundFormTable[] = {
            { .Name = "roundsd", .Cost = OneInstruction, .Matches = &roundsDoubleBy, .Expand = &expandRoundDouble, .Unread = 2 },
        };
        constexpr Form GetStateAtFormTable[] = { { "movsd from the stack's registers", SixInstructions, &accessesFloatArray, &expandGetFloatAt, NoConditionRead, ConditionLeft::None, &arrayImmediates } };
        constexpr Form SetStateAtFormTable[] = { { "movsd to the stack's registers", SixInstructions, &accessesFloatArray, &expandSetFloatAt, NoConditionRead, ConditionLeft::None, &arrayImmediates } };
        constexpr Form UnspecifiedFormTable[] = { { "nothing", 0, &unspecifiesFlags, &expandUnspecified } };
        constexpr Form SetStateFormTable[] = {
            { .Name = "lahf", .Cost = OneInstruction, .Matches = &storesStatus, .Expand = &expandStatusIntoHigh, .ReadsInstead = &statusInstead },
            { "mov to home", OneInstruction, &accessesInteger, &expandSetState, NoConditionRead, ConditionLeft::None, &setStateImmediates },
            { .Name = "bit to home", .Cost = FourInstructions, .Matches = &accessesBit, .Expand = &expandSetStateBit, .ImmediatesRead = &bitImmediates, .TakesImage = true },
            { "vector to home", OneInstruction, &accessesVector, &expandSetStateVector },
            { "status flags", OneInstruction, &accessesStatus, &expandSetStatus }
        };
        // The flags of a kind as the instruction that computes it leaves them, the guest's
        // where the flagsof is of an operation the i386 has: its own, on the operands.
        constexpr Form FlagsOfFormTable[] = {
            { .Name = "cmp", .Cost = OneInstruction, .Matches = &computesFlags<bil::FlagsKind::Sub>, .Expand = &expandCompareFlags, .ImmediatesRead = &flagsImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand },
            { .Name = "test of a high byte", .Cost = OneInstruction, .Matches = &testsHighByte, .Expand = &expandTestHighByte, .Unread = FirstOperand },
            { "test", OneInstruction, &computesFlags<bil::FlagsKind::Logic>, &expandTestFlags },
            { .Name = "ucomiss", .Cost = OneInstruction, .Matches = &comparesFloatFlags<bil::Type::F32>, .Expand = &expandFloatCompareFlags<bil::Type::F32>, .FoldsLoad = SecondOperand },
            { .Name = "ucomisd", .Cost = OneInstruction, .Matches = &comparesFloatFlags<bil::Type::F64>, .Expand = &expandFloatCompareFlags<bil::Type::F64>, .FoldsLoad = SecondOperand },
            { .Name = "copy, add", .Cost = TwoInstructions, .Matches = &computesFlags<bil::FlagsKind::Add>, .Expand = &expandComputedFlags<Code::Add, 2, false>, .ImmediatesRead = &flagsImmediates, .FoldsLowBits = FirstOperand | SecondOperand },
            { "copy, adc", TwoInstructions, &computesFlags<bil::FlagsKind::AddWithCarry>, &expandComputedFlags<Code::AddCarry, 2, true>, NoConditionRead, ConditionLeft::None, &flagsImmediates },
            { "copy, sbb", TwoInstructions, &computesFlags<bil::FlagsKind::SubWithBorrow>, &expandComputedFlags<Code::SubBorrow, 2, true>, NoConditionRead, ConditionLeft::None, &flagsImmediates },
            { "copy, inc", TwoInstructions, &computesFlags<bil::FlagsKind::Increment>, &expandComputedFlags<Code::Increment, 1, true> },
            { "copy, dec", TwoInstructions, &computesFlags<bil::FlagsKind::Decrement>, &expandComputedFlags<Code::Decrement, 1, true> },
            { "copy, neg", TwoInstructions, &computesFlags<bil::FlagsKind::Negate>, &expandComputedFlags<Code::Neg, 1, false> },
            { "copy, shl", TwoInstructions, &computesFlagsByConstant<bil::FlagsKind::ShiftLeft>, &expandPassingFlags<Code::ShiftLeftPassing>, NoConditionRead, ConditionLeft::None, &countImmediates },
            { "copy, shr", TwoInstructions, &computesFlagsByConstant<bil::FlagsKind::ShiftRight>, &expandPassingFlags<Code::ShiftRightPassing>, NoConditionRead, ConditionLeft::None, &countImmediates },
            { "copy, sar", TwoInstructions, &computesFlagsByConstant<bil::FlagsKind::ShiftRightArithmetic>, &expandPassingFlags<Code::ShiftRightArithmeticPassing>, NoConditionRead, ConditionLeft::None, &countImmediates },
            { "copy, rol", TwoInstructions, &computesFlagsByConstant<bil::FlagsKind::RotateLeft>, &expandPassingFlags<Code::RotateLeftPassing>, NoConditionRead, ConditionLeft::None, &countImmediates },
            { "copy, ror", TwoInstructions, &computesFlagsByConstant<bil::FlagsKind::RotateRight>, &expandPassingFlags<Code::RotateRightPassing>, NoConditionRead, ConditionLeft::None, &countImmediates },
            { "bt", OneInstruction, &computesFlagsByConstant<bil::FlagsKind::BitTest>, &expandPassingFlags<Code::BitTestPassing>, NoConditionRead, ConditionLeft::None, &countImmediates },
            { "bt by a register", OneInstruction, &testsBitByRegister, &expandBitTestByRegister },
            { "copy, shl by cl", SixInstructions, &computesFlagsByRegister<bil::FlagsKind::ShiftLeft>, &expandPassingFlagsByRegister<Code::ShiftLeftPassingBy> },
            { "copy, shr by cl", SixInstructions, &computesFlagsByRegister<bil::FlagsKind::ShiftRight>, &expandPassingFlagsByRegister<Code::ShiftRightPassingBy> },
            { "copy, sar by cl", SixInstructions, &computesFlagsByRegister<bil::FlagsKind::ShiftRightArithmetic>, &expandPassingFlagsByRegister<Code::ShiftRightArithmeticPassingBy> },
            { "copy, rol by cl", SixInstructions, &computesFlagsByRegister<bil::FlagsKind::RotateLeft>, &expandPassingFlagsByRegister<Code::RotateLeftPassingBy> },
            { "copy, ror by cl", SixInstructions, &computesFlagsByRegister<bil::FlagsKind::RotateRight>, &expandPassingFlagsByRegister<Code::RotateRightPassingBy> },
            { "mov, add, copy, imul", FourInstructions, &multipliesSignedFlags, &expandSignedMultiplyFlags }
        };
        constexpr Form ConditionFormTable[] = { { "setcc", TwoInstructions, &computes<bil::maskOf(bil::Type::I1)>, &expandCondition, NoConditionRead, ConditionLeft::Own } };
        constexpr Form FlagBitFormTable[] = { { "setcc", TwoInstructions, &readsConditionFlag, &expandFlagBit, NoConditionRead, ConditionLeft::Own } };
        constexpr Form FlagsBitsFormTable[] = { { "pushfq, pop, and", ThreeInstructions, &computes<bil::maskOf(bil::Type::I32)>, &expandFlagsBits } };
        constexpr Form FlagsFromFormTable[] = {
            { "and, push, popfq", FourInstructions, &computes<bil::maskOf(bil::Type::Flags)>, &expandFlagsFrom },
            { .Name = "ucomisd", .Cost = OneInstruction, .Matches = &comparesInFlags, .Expand = &expandComparisonFlags, .ReadsInstead = &comparisonInstead }
        };
        constexpr Form JumpFormTable[] = { LinkedJumpForm };
        constexpr Form BranchFormTable[] = { { "test, je, linked exits", FourInstructions, &matchesExit, &expandBranch, ConditionRead, ConditionLeft::None } };
        constexpr Form ExitIfFormTable[] = { { "test, je, linked exit", ThreeInstructions, &matchesExit, &expandExitIf, ConditionRead, ConditionLeft::None } };
        // A narrow division first, the guest's DIV and IDIV as the lifter makes them.
        constexpr Form DivUnsignedFormTable[] = {
            { .Name = "div of halves", .Cost = FourInstructions, .Matches = &dividesNarrow<false>, .Expand = &expandNarrowDivision<false, false>, .ReadsInstead = &narrowInstead, .Divides = true },
            { "test, div", SevenInstructions, &dividesWhole<false>, &expandDivide<false, false> },
        };
        constexpr Form DivSignedFormTable[] = {
            { .Name = "idiv of halves", .Cost = FourInstructions, .Matches = &dividesNarrow<true>, .Expand = &expandNarrowDivision<true, false>, .ReadsInstead = &narrowInstead, .Divides = true },
            { "test, cmp, neg, idiv", ThirteenInstructions, &dividesWhole<true>, &expandDivide<true, false> },
        };
        constexpr Form RemUnsignedFormTable[] = {
            { .Name = "div of halves", .Cost = FourInstructions, .Matches = &dividesNarrow<false>, .Expand = &expandNarrowDivision<false, true>, .ReadsInstead = &narrowInstead },
            { "test, div", SevenInstructions, &dividesWhole<false>, &expandDivide<false, true> },
        };
        constexpr Form RemSignedFormTable[] = {
            { .Name = "idiv of halves", .Cost = FourInstructions, .Matches = &dividesNarrow<true>, .Expand = &expandNarrowDivision<true, true>, .ReadsInstead = &narrowInstead },
            { "test, cmp, neg, idiv", ThirteenInstructions, &dividesWhole<true>, &expandDivide<true, true> },
        };
        constexpr Form FaultIfFormTable[] = { { "test, je, stop", ThreeInstructions, &matchesExit, &expandFaultIf, ConditionRead, ConditionLeft::None } };
        constexpr Form ExitFormTable[] = { DispatchedExitForm };
        constexpr Form StopFormTable[] = { StopForm };
        constexpr Form CallFormTable[] = { LinkedCallForm };
        constexpr Form IndirectFormTable[] = { IndirectJumpForm };
        constexpr Form CallIndirectFormTable[] = { IndirectCallForm };
        constexpr Form ReturnFormTable[] = { ReturnForm };
        constexpr Form LoadFormTable[] = {
            { "mov from guest", OneInstruction, &accessesGuestInteger, &expandLoad, NoConditionRead, ConditionLeft::None, nullptr, true },
            { "movss from guest", OneInstruction, &accessesGuest<bil::Type::F32>, &expandLoadVector<Code::LoadSingle>, NoConditionRead, ConditionLeft::None, nullptr, true },
            { "movsd from guest", OneInstruction, &accessesGuest<bil::Type::F64>, &expandLoadVector<Code::LoadDouble>, NoConditionRead, ConditionLeft::None, nullptr, true },
            { "movups from guest", OneInstruction, &accessesGuest<bil::Type::V128>, &expandLoadVector<Code::LoadVector>, NoConditionRead, ConditionLeft::None, nullptr, true }
        };
        constexpr Form StoreFormTable[] = {
            { .Name = "mov to guest, marks", .Cost = ThirteenInstructions, .Matches = &accessesGuestInteger, .Expand = &expandStore, .ImmediatesRead = &storeImmediates, .FoldsUnmarkedAddress = true, .SharesMarks = true, .FoldsLowBits = SecondOperand, .FoldsUpdate = true },
            { .Name = "movss to guest, marks", .Cost = ThirteenInstructions, .Matches = &accessesGuest<bil::Type::F32>, .Expand = &expandStoreVector<Code::StoreSingle>, .FoldsUnmarkedAddress = true, .SharesMarks = true },
            { .Name = "movsd to guest, marks", .Cost = ThirteenInstructions, .Matches = &accessesGuest<bil::Type::F64>, .Expand = &expandStoreVector<Code::StoreDouble>, .FoldsUnmarkedAddress = true, .SharesMarks = true },
            { .Name = "movups to guest, marks", .Cost = ThirteenInstructions, .Matches = &accessesGuest<bil::Type::V128>, .Expand = &expandStoreVector<Code::StoreVector>, .FoldsUnmarkedAddress = true, .SharesMarks = true }
        };
        constexpr Form ExtractFormTable[] = { { "movzx", OneInstruction, &extractsLow, &expandExtractLow }, { "shifts", ThreeInstructions, &computes<bil::BitTypeMask>, &expandExtract } };
        constexpr Form InsertFormTable[] = { { .Name = "computed in the low bits", .Cost = 0, .Matches = &insertsComputed, .Expand = &expandInsertComputed },
                                             { .Name = "setcc or mov of the low byte", .Cost = TwoInstructions, .Matches = &insertsByte, .Expand = &expandInsertLow, .ConditionsRead = SecondOperand, .ImmediatesRead = &insertLowImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = SecondOperand },
                                             { .Name = "mov of the low bits", .Cost = TwoInstructions, .Matches = &insertsLow, .Expand = &expandInsertLow, .ImmediatesRead = &insertLowImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = SecondOperand },
                                             { "and, shifts, or", SevenInstructions, &computes<bil::IntegerTypeMask>, &expandInsert } };
        bool readOnlyBy(const bil::Block& code, std::uint32_t value, std::uint32_t user);

        // An addition or a subtraction of CF, zero-extended, of an earlier instruction's
        // flags, to one of the same kind that nothing else reads, of 8, 16 or 32 bits, as
        // the guest's ADC and SBB are: the operands of that one, First and Second, and the
        // flags, Flags. Held where Second is a constant the instruction holds as its
        // immediate. Or of CF to any other value, First, as ADC and SBB of zero are where
        // the addition or the subtraction of zero is simplified away: Zero, Second
        // NoOperation and Held. First is NoOperation of any other operation.
        struct Carried
        {
            std::uint32_t First = NoOperation;
            std::uint32_t Second = NoOperation;
            std::uint32_t Flags = NoOperation;
            bool Held = false;
            bool Zero = false;
        };

        Carried carriedOf(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& operation = operations[index];
            const bil::Type type = operation.DataType;
            if ((operation.Code != bil::Opcode::Add && operation.Code != bil::Opcode::Sub) || (type != bil::Type::I8 && type != bil::Type::I16 && type != bil::Type::I32))
            {
                return {};
            }
            const std::uint32_t inner = operation.Operands[0];
            const std::uint32_t extended = operation.Operands[1];
            const bil::Operation& first = operations[inner];
            const bil::Operation& extension = operations[extended];
            if (extension.Code != bil::Opcode::ZeroExtend || !readOnlyBy(source.Code, extended, index))
            {
                return {};
            }
            const std::uint32_t carry = extension.Operands[0];
            const bil::Operation& bit = operations[carry];
            if (bit.Code != bil::Opcode::FlagBit || bit.Immediate != 0 || !readOnlyBy(source.Code, carry, extended))
            {
                return {};
            }
            if (first.Code != operation.Code || first.DataType != type || !readOnlyBy(source.Code, inner, index))
            {
                return { .First = inner, .Second = NoOperation, .Flags = bit.Operands[0], .Held = true, .Zero = true };
            }
            return { .First = first.Operands[0], .Second = first.Operands[1], .Flags = bit.Operands[0], .Held = immediateAt(source, inner, 1, bil::bitWidth(type)).has_value(), .Zero = false };
        }

        bool carries(const CoverSource& source, std::uint32_t index)
        {
            return carriedOf(source, index).First != NoOperation;
        }

        // Of Form::ReadsInstead: the two operands and the flags, but for a constant held.
        std::uint32_t carriedInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            const Carried carried = carriedOf(source, index);
            if (carried.Held)
            {
                values = { carried.First, carried.Flags, NoOperation };
                return 2;
            }
            values = { carried.First, carried.Second, carried.Flags };
            return 3;
        }

        // The flagsof soon after of the guest's flags adc or sbb leaves, of the same
        // operands and flags before, at the type's width, and made by no other form yet:
        // its index, NoOperation where there is none.
        std::uint32_t carriedFlags(const CoverSource& source, std::uint32_t index, const Carried& carried, bil::FlagsKind kind, const CoverTarget& target)
        {
            const auto count = static_cast<std::uint32_t>(source.Code.Operations.size());
            for (std::uint32_t later = index + 1; target.Fuses && later < count && later - index <= FusionReach; later++)
            {
                const bil::Operation& operation = source.Code.Operations[later];
                if (operation.Code == bil::Opcode::FlagsOf && bil::kindOf(operation.Auxiliary) == kind && bil::widthOf(operation.Auxiliary) == source.Code.Operations[index].DataType && operation.Operands[0] == carried.First && (carried.Zero ? isZero(source, operation.Operands[1]) : operation.Operands[1] == carried.Second) && operation.Operands[2] == carried.Flags && target.RegisterOf[later] == NoRegister)
                {
                    return later;
                }
            }
            return NoOperation;
        }

        // The result becomes the first operand, then Instruction, adc or sbb, adds or
        // subtracts the second and CF of the flags, which it reads in the flags register,
        // in the type's own bits: of values zero-extended, it leaves none above them. A
        // flagsof of the flags it leaves, where the block's forms fuse, is that register.
        template <Code Instruction>
        void expandCarried(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const Carried carried = carriedOf(source, index);
            const bil::Operation& operation = source.Code.Operations[index];
            const auto width = static_cast<std::uint8_t>(bil::bitWidth(operation.DataType));
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(target.RegisterOf[carried.First], Access::Read), index);
            Operand second = immediateOperand(0);
            if (!carried.Zero)
            {
                second = carried.Held ? immediateOperand(*immediateAt(source, operation.Operands[0], 1, width)) : virtualOperand(target.RegisterOf[carried.Second], Access::Read);
            }
            const std::uint32_t later = carriedFlags(source, index, carried, Instruction == Code::AddCarry ? bil::FlagsKind::AddWithCarry : bil::FlagsKind::SubWithBorrow, target);
            std::uint32_t flags = NoRegister;
            if (later != NoOperation)
            {
                flags = target.Out.add(bil::Type::Flags);
                target.RegisterOf[later] = flags;
            }
            else
            {
                flags = target.Out.flags();
            }
            target.Out.passing(target.RegisterOf[carried.Flags], flags, codeOf(Instruction), width, { virtualOperand(result, Access::ReadWrite), second }, index);
        }

        constexpr Form AddFormTable[] = {
            { .Name = "copy, adc", .Cost = OneInstruction, .Matches = &carries, .Expand = &expandCarried<Code::AddCarry>, .ReadsInstead = &carriedInstead },
            { .Name = "in the low bits", .Cost = OneInstruction, .Matches = &computesInLow, .Expand = &expandInLow, .ImmediatesRead = &lowImmediates, .Unread = FirstOperand },
            { .Name = "add from guest", .Cost = TwoInstructions, .Matches = &computesLoaded<bil::IntegerTypeMask>, .Expand = &expandBinary<Code::Add, true, true>, .ImmediatesRead = &binaryImmediates, .FoldsOffset = true, .FoldsLoad = SecondOperand },
            { .Name = "add", .Cost = ThreeInstructions, .Matches = &computes<bil::IntegerTypeMask>, .Expand = &expandBinary<Code::Add, true, true>, .ImmediatesRead = &binaryImmediates, .FoldsOffset = true, .FoldsLowBits = FirstOperand | SecondOperand }
        };
        constexpr Form SubFormTable[] = {
            { .Name = "copy, sbb", .Cost = OneInstruction, .Matches = &carries, .Expand = &expandCarried<Code::SubBorrow>, .ReadsInstead = &carriedInstead },
            { .Name = "in the low bits", .Cost = OneInstruction, .Matches = &computesInLow, .Expand = &expandInLow, .ImmediatesRead = &lowImmediates, .Unread = FirstOperand },
            { .Name = "sub from guest", .Cost = TwoInstructions, .Matches = &computesLoaded<bil::IntegerTypeMask>, .Expand = &expandBinary<Code::Sub, true, true>, .ImmediatesRead = &binaryImmediates, .FoldsOffset = true, .FoldsLoad = SecondOperand },
            { .Name = "sub", .Cost = ThreeInstructions, .Matches = &computes<bil::IntegerTypeMask>, .Expand = &expandBinary<Code::Sub, true, true>, .ImmediatesRead = &binaryImmediates, .FoldsOffset = true, .FoldsLowBits = FirstOperand | SecondOperand }
        };

        // The value a bit's number is, as an instruction may read it, of the value an
        // operation reads as one: through truncations and zero extensions, an and with a
        // constant below width, whose value is below width too whatever truncates or
        // extends it. NoOperation where its value is not known below width so.
        std::uint32_t bitNumberOf(const bil::Block& code, std::uint32_t value, unsigned width)
        {
            constexpr std::uint32_t Reach = 4;
            for (std::uint32_t step = 0; step < Reach; step++)
            {
                const bil::Operation& operation = code.Operations[value];
                if (operation.Code == bil::Opcode::Truncate || operation.Code == bil::Opcode::ZeroExtend)
                {
                    value = operation.Operands[0];
                    continue;
                }
                if (operation.Code != bil::Opcode::And || !bil::isIn(operation.DataType, bil::IntegerTypeMask))
                {
                    return NoOperation;
                }
                for (std::uint32_t side = 0; side < 2; side++)
                {
                    const bil::Operation& constant = code.Operations[operation.Operands[side]];
                    if (constant.Code == bil::Opcode::Const && constant.Immediate < width)
                    {
                        return value;
                    }
                }
                return NoOperation;
            }
            return NoOperation;
        }

        // Whether nothing after the value reads it but the operation at user.
        bool readOnlyBy(const bil::Block& code, std::uint32_t value, std::uint32_t user)
        {
            for (std::uint32_t later = value + 1; later < code.Operations.size(); later++)
            {
                const bil::Operation& operation = code.Operations[later];
                const std::uint32_t operands = bil::operandCount(operation);
                for (std::uint32_t operand = 0; later != user && operand < operands; operand++)
                {
                    if (operation.Operands[operand] == value)
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // Of an and, an or or a xor of 8, 16 or 32 bits: the operand that is a mask of one
        // bit, a left shift of one by a number bitNumberOf knows below the type's width,
        // complemented for an and, read by nothing else, so that what computes it goes;
        // and the value that numbers the bit. Number is NoOperation where neither operand
        // is one.
        struct BitMask
        {
            std::uint32_t Operand = 0;
            std::uint32_t Number = NoOperation;
        };

        BitMask bitMaskOf(const CoverSource& source, std::uint32_t index)
        {
            const std::vector<bil::Operation>& operations = source.Code.Operations;
            const bil::Operation& operation = operations[index];
            const bil::Type type = operation.DataType;
            if (type != bil::Type::I8 && type != bil::Type::I16 && type != bil::Type::I32)
            {
                return {};
            }
            for (std::uint32_t operand = 0; operand < 2; operand++)
            {
                std::uint32_t mask = operation.Operands[operand];
                std::uint32_t user = index;
                if (operation.Code == bil::Opcode::And)
                {
                    const bil::Operation& complement = operations[mask];
                    if (complement.Code != bil::Opcode::Not || complement.DataType != type || !readOnlyBy(source.Code, mask, index))
                    {
                        continue;
                    }
                    user = mask;
                    mask = complement.Operands[0];
                }
                const bil::Operation& shift = operations[mask];
                if (shift.Code != bil::Opcode::ShiftLeft || shift.DataType != type || !readOnlyBy(source.Code, mask, user))
                {
                    continue;
                }
                const bil::Operation& one = operations[shift.Operands[0]];
                if (one.Code != bil::Opcode::Const || one.Immediate != 1)
                {
                    continue;
                }
                if (const std::uint32_t number = bitNumberOf(source.Code, shift.Operands[1], bil::bitWidth(type)); number != NoOperation)
                {
                    return { .Operand = operand, .Number = number };
                }
            }
            return {};
        }

        // Whether the operation is an and, an or or a xor of a value and a mask of one bit,
        // as bitMaskOf finds one.
        bool changesBit(const CoverSource& source, std::uint32_t index)
        {
            return bitMaskOf(source, index).Number != NoOperation;
        }

        // Of Form::ReadsInstead: the operand other than the mask, and the bit's number.
        std::uint32_t bitInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            const BitMask mask = bitMaskOf(source, index);
            values = { source.Code.Operations[index].Operands[1 - mask.Operand], mask.Number, NoOperation };
            return 2;
        }

        // The result becomes the operand other than the mask, then Instruction clears,
        // sets or flips the bit its number's register numbers, below the type's width:
        // the bits above the type's stay clear.
        template <Code Instruction>
        void expandBit(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const BitMask mask = bitMaskOf(source, index);
            const std::uint32_t result = define(source, index, target);
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 1 - mask.Operand, target), index);
            target.Out.host(codeOf(Instruction), HalfWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(target.RegisterOf[mask.Number], Access::Read) }, index);
        }

        // A tree that gathers bits the image has, Host::ImageBits.
        bool gathers(const CoverSource& source, std::uint32_t index)
        {
            const GatheredBits gathered = gatheredBitsOf(source.Code, index);
            return gathered.Found && (gathered.Mask & ~source.Target.ImageBits) == 0;
        }

        // Of Form::ReadsInstead: the flags whose bits the tree gathers, and its other
        // leaves but constants, which are immediates.
        std::uint32_t gatheredInstead(const CoverSource& source, std::uint32_t index, ReadInstead& values)
        {
            const GatheredBits gathered = gatheredBitsOf(source.Code, index);
            std::uint32_t count = 0;
            values[count++] = gathered.Flags;
            for (std::uint32_t other = 0; other < gathered.OtherCount; other++)
            {
                if (source.Code.Operations[gathered.Others[other]].Code != bil::Opcode::Const)
                {
                    values[count++] = gathered.Others[other];
                }
            }
            return count;
        }

        // The tree's flag bits from the image of their flags, Host::ImageShift above
        // their own, masked and moved once to their places, then or'd with its other
        // leaves.
        void expandGathered(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const GatheredBits gathered = gatheredBitsOf(source.Code, index);
            const std::uint32_t image = imageFlags(source, target, gathered.Flags, index);
            const std::uint32_t result = define(source, index, target);
            const std::int32_t distance = gathered.Distance - source.Target.ImageShift;
            const auto mask = static_cast<std::int64_t>(gathered.Mask << source.Target.ImageShift);
            target.Out.copy(virtualOperand(result, Access::Write), virtualOperand(image, Access::Read), index);
            // Shifted down before it is masked, so that the mask is a byte's where the bits
            // end in one.
            if (distance < 0)
            {
                target.Out.host(codeOf(Code::ShiftRight), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(-distance) }, index);
            }
            target.Out.host(codeOf(Code::And), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(distance < 0 ? mask >> -distance : mask) }, index);
            if (distance > 0)
            {
                target.Out.host(codeOf(Code::ShiftLeft), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(distance) }, index);
            }
            for (std::uint32_t at = 0; at < gathered.OtherCount; at++)
            {
                const std::uint32_t other = gathered.Others[at];
                const bil::Operation& operation = source.Code.Operations[other];
                if (operation.Code == bil::Opcode::Const)
                {
                    if (operation.Immediate != 0)
                    {
                        target.Out.host(codeOf(Code::Or), HalfWidth, { virtualOperand(result, Access::ReadWrite), immediateOperand(static_cast<std::int64_t>(operation.Immediate)) }, index);
                    }
                    continue;
                }
                target.Out.host(codeOf(Code::Or), HalfWidth, { virtualOperand(result, Access::ReadWrite), virtualOperand(target.RegisterOf[other], Access::Read) }, index);
            }
        }

        // Of values zero-extended, and of i1s, these leave no bit above the type's.
        constexpr Form AndFormTable[] = {
            { .Name = "in the low bits", .Cost = OneInstruction, .Matches = &computesInLow, .Expand = &expandInLow, .ImmediatesRead = &lowImmediates, .Unread = FirstOperand },
            { .Name = "and from guest", .Cost = OneInstruction, .Matches = &computesLoaded<bil::BitTypeMask>, .Expand = &expandBinary<Code::And, false, true>, .ImmediatesRead = &binaryImmediates, .FoldsLoad = SecondOperand },
            { .Name = "and", .Cost = TwoInstructions, .Matches = &computes<bil::BitTypeMask>, .Expand = &expandBinary<Code::And, false, true>, .ImmediatesRead = &binaryImmediates, .FoldsLowBits = FirstOperand | SecondOperand },
            { .Name = "copy, btr", .Cost = OneInstruction, .Matches = &changesBit, .Expand = &expandBit<Code::BitReset>, .ReadsInstead = &bitInstead }
        };
        constexpr Form OrFormTable[] = {
            { .Name = "and, shl of the flags' image", .Cost = OneInstruction, .Matches = &gathers, .Expand = &expandGathered, .ReadsInstead = &gatheredInstead, .Gathers = true },
            { .Name = "in the low bits", .Cost = OneInstruction, .Matches = &computesInLow, .Expand = &expandInLow, .ImmediatesRead = &lowImmediates, .Unread = FirstOperand },
            { .Name = "or from guest", .Cost = OneInstruction, .Matches = &computesLoaded<bil::BitTypeMask>, .Expand = &expandBinary<Code::Or, false, true>, .ImmediatesRead = &binaryImmediates, .FoldsLoad = SecondOperand },
            { .Name = "or", .Cost = TwoInstructions, .Matches = &computes<bil::BitTypeMask>, .Expand = &expandBinary<Code::Or, false, true>, .ImmediatesRead = &binaryImmediates, .FoldsLowBits = FirstOperand | SecondOperand },
            { .Name = "copy, bts", .Cost = OneInstruction, .Matches = &changesBit, .Expand = &expandBit<Code::BitSet>, .ReadsInstead = &bitInstead }
        };
        constexpr Form XorFormTable[] = {
            { .Name = "in the low bits", .Cost = OneInstruction, .Matches = &computesInLow, .Expand = &expandInLow, .ImmediatesRead = &lowImmediates, .Unread = FirstOperand },
            { .Name = "xor from guest", .Cost = OneInstruction, .Matches = &computesLoaded<bil::BitTypeMask>, .Expand = &expandBinary<Code::Xor, false, true>, .ImmediatesRead = &binaryImmediates, .FoldsLoad = SecondOperand },
            { .Name = "xor", .Cost = TwoInstructions, .Matches = &computes<bil::BitTypeMask>, .Expand = &expandBinary<Code::Xor, false, true>, .ImmediatesRead = &binaryImmediates, .FoldsLowBits = FirstOperand | SecondOperand },
            { .Name = "copy, btc", .Cost = OneInstruction, .Matches = &changesBit, .Expand = &expandBit<Code::BitComplement>, .ReadsInstead = &bitInstead }
        };
        constexpr Form NotFormTable[] = {
            { .Name = "in the low bits", .Cost = OneInstruction, .Matches = &computesInLow, .Expand = &expandInLow, .Unread = FirstOperand },
            { "not", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandUnary<Code::Not> },
            { "xor 1", TwoInstructions, &computes<bil::maskOf(bil::Type::I1)>, &expandNotBit, ConditionRead, ConditionLeft::Operand }
        };
        constexpr Form NegFormTable[] = { { "neg", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandUnary<Code::Neg> } };
        constexpr Form ZeroExtendFormTable[] = { { "setcc of a condition", OneInstruction, &extendsBit, &expandZeroExtendBit, ConditionRead, ConditionLeft::Operand }, { "copy", OneInstruction, &computes<bil::IntegerTypeMask>, &expandZeroExtend } };
        // The types narrower than a register write.
        constexpr bil::TypeMask NarrowTypeMask = bil::maskOf(bil::Type::I8) | bil::maskOf(bil::Type::I16);
        constexpr Form TruncateFormTable[] = {
            { "mov low half", OneInstruction, &computes<bil::maskOf(bil::Type::I32)>, &expandTruncateHalf },
            { "movzx", OneInstruction, &computes<NarrowTypeMask>, &expandTruncateNarrow },
            { "and 1", TwoInstructions, &computes<bil::maskOf(bil::Type::I1)>, &expandTruncateBit }
        };
        // Operands are zero-extended, and compared in their own bits: below and less are
        // the unsigned and the signed orders.
        constexpr Form EqualFormTable[] = { { .Name = "cmp, sete", .Cost = ThreeInstructions, .Matches = &compares<bil::BitTypeMask>, .Expand = &expandCompare<Condition::Equal>, .Left = ConditionLeft::Own, .ImmediatesRead = &compareImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand } };
        constexpr Form NotEqualFormTable[] = { { .Name = "cmp, setne", .Cost = ThreeInstructions, .Matches = &compares<bil::BitTypeMask>, .Expand = &expandCompare<Condition::NotEqual>, .Left = ConditionLeft::Own, .ImmediatesRead = &compareImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand } };
        constexpr Form LessUnsignedFormTable[] = { { .Name = "cmp, setb", .Cost = ThreeInstructions, .Matches = &compares<bil::IntegerTypeMask>, .Expand = &expandCompare<Condition::Below>, .Left = ConditionLeft::Own, .ImmediatesRead = &compareImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand } };
        constexpr Form LessEqualUnsignedFormTable[] = { { .Name = "cmp, setbe", .Cost = ThreeInstructions, .Matches = &compares<bil::IntegerTypeMask>, .Expand = &expandCompare<Condition::BelowEqual>, .Left = ConditionLeft::Own, .ImmediatesRead = &compareImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand } };
        constexpr Form LessSignedFormTable[] = { { .Name = "cmp, setl", .Cost = ThreeInstructions, .Matches = &compares<bil::IntegerTypeMask>, .Expand = &expandCompare<Condition::Less>, .Left = ConditionLeft::Own, .ImmediatesRead = &compareImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand } };
        constexpr Form LessEqualSignedFormTable[] = { { .Name = "cmp, setle", .Cost = ThreeInstructions, .Matches = &compares<bil::IntegerTypeMask>, .Expand = &expandCompare<Condition::LessEqual>, .Left = ConditionLeft::Own, .ImmediatesRead = &compareImmediates, .FoldsLoad = SecondOperand, .FoldsLowBits = FirstOperand | SecondOperand } };
        constexpr Form FCmpEqualFormTable[] = {
            { "ucomiss, sete, setnp, and", SixInstructions, &comparesScalars<bil::Type::F32>, &expandEqualFloats<Code::CompareSingles, VectorWidth> },
            { "ucomisd, sete, setnp, and", SixInstructions, &comparesScalars<bil::Type::F64>, &expandEqualFloats<Code::CompareDoubles, VectorWidth> },
        };
        constexpr Form FCmpLessFormTable[] = {
            { "ucomiss, seta", ThreeInstructions, &comparesScalars<bil::Type::F32>, &expandCompareFloats<Code::CompareSingles, VectorWidth, Condition::Above, true>, NoConditionRead, ConditionLeft::Own },
            { "ucomisd, seta", ThreeInstructions, &comparesScalars<bil::Type::F64>, &expandCompareFloats<Code::CompareDoubles, VectorWidth, Condition::Above, true>, NoConditionRead, ConditionLeft::Own },
        };
        constexpr Form FCmpLessEqualFormTable[] = {
            { "ucomiss, setae", ThreeInstructions, &comparesScalars<bil::Type::F32>, &expandCompareFloats<Code::CompareSingles, VectorWidth, Condition::NotBelow, true>, NoConditionRead, ConditionLeft::Own },
            { "ucomisd, setae", ThreeInstructions, &comparesScalars<bil::Type::F64>, &expandCompareFloats<Code::CompareDoubles, VectorWidth, Condition::NotBelow, true>, NoConditionRead, ConditionLeft::Own },
        };
        constexpr Form FCmpUnorderedFormTable[] = {
            { "ucomiss, setp", ThreeInstructions, &comparesScalars<bil::Type::F32>, &expandCompareFloats<Code::CompareSingles, VectorWidth, Condition::Parity, false>, NoConditionRead, ConditionLeft::Own },
            { "ucomisd, setp", ThreeInstructions, &comparesScalars<bil::Type::F64>, &expandCompareFloats<Code::CompareDoubles, VectorWidth, Condition::Parity, false>, NoConditionRead, ConditionLeft::Own },
        };
        constexpr Form SelectFormTable[] = { { "test, cmovne", ThreeInstructions, &computes<bil::BitTypeMask>, &expandSelect, ConditionRead, ConditionLeft::None } };

        // imul has no form of 8 bits: the product's low half is the same computed in more.
        bool multipliesByConstant(const CoverSource& source, std::uint32_t index)
        {
            return computes<bil::IntegerTypeMask>(source, index) && binaryImmediates(source, index) != 0;
        }

        // The result becomes operand 0's product with the constant operand 1, imul's
        // immediate, narrowed to the type's bits; with the constant in a register, as
        // without immediates, operand 0 times that register.
        void expandMultiplyByConstant(const CoverSource& source, std::uint32_t index, CoverTarget& target)
        {
            const bil::Type type = source.Code.Operations[index].DataType;
            const std::uint8_t width = computedWidth(type);
            const Operand constant = readOf(source, index, 1, width, target);
            const std::uint32_t result = define(source, index, target);
            // The result a copy of operand 0 first, as of the others, which the allocation
            // may have where operand 0 is: of it into another register, imul of three
            // operands left the allocation two values where one did.
            target.Out.copy(virtualOperand(result, Access::Write), operandOf(source, index, 0, target), index);
            if (constant.Kind == OperandKind::Immediate)
            {
                target.Out.host(codeOf(Code::MultiplyImmediate), width, { virtualOperand(result, Access::Write), virtualOperand(result, Access::Read), constant }, index);
            }
            else
            {
                target.Out.host(codeOf(Code::Multiply), width, { virtualOperand(result, Access::ReadWrite), constant }, index);
            }
            narrow(target.Out, result, type, index);
        }

        constexpr Form MulFormTable[] = {
            { .Name = "imul by immediate", .Cost = OneInstruction, .Matches = &multipliesByConstant, .Expand = &expandMultiplyByConstant, .ImmediatesRead = &binaryImmediates },
            { "imul", ThreeInstructions, &computes<bil::IntegerTypeMask>, &expandBinary<Code::Multiply, true, false> }
        };
        constexpr Form PopCountFormTable[] = { { "popcnt", OneInstruction, &countsSet, &expandCountSet } };
        constexpr Form LeadingZerosFormTable[] = { { "lzcnt", OneInstruction, &countsLeadingZeros, &expandCountLeadingZeros } };
        constexpr Form FromExtendedFormTable[] = { { "normal f80 in line", SixInstructions, &convertsFromExtended, &expandFromExtended } };
        constexpr Form ToExtendedFormTable[] = {
            { "f64 in line", SixInstructions, &convertsAllToExtended, &expandToExtended<true> },
            { "normal f64 in line", SixInstructions, &convertsToExtended, &expandToExtended<false> }
        };
        // By a count the block does not have known, where the processor shifts by a
        // register's: the rotates have no such instruction, and are the handler's.
        constexpr Form ShiftLeftFormTable[] = {
            { "shl by constant", TwoInstructions, &shiftsByConstant, &expandShiftByConstant<Code::ShiftLeft>, NoConditionRead, ConditionLeft::None, &shiftImmediates },
            { .Name = "shl by cl", .Cost = TwoInstructions, .Matches = &shiftsByCount, .Expand = &expandShiftByCount<Code::ShiftLeftByCount, Code::ShiftLeftBy>, .Unread = SecondOperand },
            { .Name = "shlx by the count's register", .Cost = ThreeInstructions, .Matches = &shiftsByLowBits, .Expand = &expandShiftByLowBits<Code::ShiftLeftBy>, .ReadsInstead = &countInstead },
            { "shlx", FourInstructions, &shiftsByRegister, &expandShiftByRegister<Code::ShiftLeftBy, false, true> }
        };
        constexpr Form ShiftRightFormTable[] = {
            { "shr by constant", TwoInstructions, &shiftsByConstant, &expandShiftByConstant<Code::ShiftRight>, NoConditionRead, ConditionLeft::None, &shiftImmediates },
            { .Name = "shr by cl", .Cost = TwoInstructions, .Matches = &shiftsByCount, .Expand = &expandShiftByCount<Code::ShiftRightByCount, Code::ShiftRightBy>, .Unread = SecondOperand },
            { .Name = "shrx by the count's register", .Cost = ThreeInstructions, .Matches = &shiftsByLowBits, .Expand = &expandShiftByLowBits<Code::ShiftRightBy>, .ReadsInstead = &countInstead },
            { "shrx", ThreeInstructions, &shiftsByRegister, &expandShiftByRegister<Code::ShiftRightBy, false, false> }
        };
        constexpr Form ShiftRightArithmeticFormTable[] = {
            { "sar by constant", TwoInstructions, &shiftsByConstant, &expandShiftByConstant<Code::ShiftRightArithmetic>, NoConditionRead, ConditionLeft::None, &shiftImmediates },
            { .Name = "sar by cl", .Cost = TwoInstructions, .Matches = &shiftsByCount, .Expand = &expandShiftByCount<Code::ShiftRightArithmeticByCount, Code::ShiftRightArithmeticBy>, .Unread = SecondOperand },
            { .Name = "sarx by the count's register", .Cost = ThreeInstructions, .Matches = &shiftsByLowBits, .Expand = &expandShiftByLowBits<Code::ShiftRightArithmeticBy>, .ReadsInstead = &countInstead },
            { "sarx", FiveInstructions, &shiftsByRegister, &expandShiftByRegister<Code::ShiftRightArithmeticBy, true, true> }
        };
        constexpr Form RotateLeftFormTable[] = { { "rol by constant", TwoInstructions, &shiftsByConstant, &expandShiftByConstant<Code::RotateLeft>, NoConditionRead, ConditionLeft::None, &shiftImmediates } };
        constexpr Form RotateRightFormTable[] = { { "ror by constant", TwoInstructions, &shiftsByConstant, &expandShiftByConstant<Code::RotateRight>, NoConditionRead, ConditionLeft::None, &shiftImmediates } };
        // The types computed in 32 bits that a narrower one extends to.
        constexpr bil::TypeMask HalfTypeMask = bil::maskOf(bil::Type::I16) | bil::maskOf(bil::Type::I32);
        constexpr Form SignExtendFormTable[] = {
            { .Name = "movsx", .Cost = TwoInstructions, .Matches = &extends<NarrowTypeMask, HalfTypeMask>, .Expand = &expandSignExtend<Code::MovSignExtend>, .FoldsLoad = FirstOperand },
            { "movsx to 64", OneInstruction, &extends<NarrowTypeMask, bil::maskOf(bil::Type::I64)>, &expandSignExtend<Code::MovSignExtendFull> },
            { "movsxd", OneInstruction, &extends<bil::maskOf(bil::Type::I32), bil::maskOf(bil::Type::I64)>, &expandSignExtend<Code::MovSignExtendHalf> },
            { "neg", ThreeInstructions, &extends<bil::maskOf(bil::Type::I1), bil::IntegerTypeMask>, &expandSignExtendBit, ConditionRead, ConditionLeft::None }
        };
        constexpr Form AddCarryFormTable[] = { { "adc, setb", FiveInstructions, &compares<bil::IntegerTypeMask>, &expandCarried<Code::AddCarry, Code::Add, Condition::Below>, NoConditionRead, ConditionLeft::Own, &carriedImmediates } };
        constexpr Form AddOverflowFormTable[] = { { "adc, seto", FiveInstructions, &compares<bil::IntegerTypeMask>, &expandCarried<Code::AddCarry, Code::Add, Condition::Overflow>, NoConditionRead, ConditionLeft::Own, &carriedImmediates } };
        constexpr Form SubBorrowFormTable[] = { { "sbb, setb", FiveInstructions, &compares<bil::IntegerTypeMask>, &expandCarried<Code::SubBorrow, Code::Compare, Condition::Below>, NoConditionRead, ConditionLeft::Own, &carriedImmediates } };
        constexpr Form SubOverflowFormTable[] = { { "sbb, seto", FiveInstructions, &compares<bil::IntegerTypeMask>, &expandCarried<Code::SubBorrow, Code::Compare, Condition::Overflow>, NoConditionRead, ConditionLeft::Own, &carriedImmediates } };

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
            at(bil::Opcode::Jump) = JumpFormTable;
            at(bil::Opcode::Branch) = BranchFormTable;
            at(bil::Opcode::ExitIf) = ExitIfFormTable;
            at(bil::Opcode::FaultIf) = FaultIfFormTable;
            at(bil::Opcode::Exit) = ExitFormTable;
            at(bil::Opcode::Stop) = StopFormTable;
            at(bil::Opcode::Call) = CallFormTable;
            at(bil::Opcode::Indirect) = IndirectFormTable;
            at(bil::Opcode::CallIndirect) = CallIndirectFormTable;
            at(bil::Opcode::Return) = ReturnFormTable;
            at(bil::Opcode::Load) = LoadFormTable;
            at(bil::Opcode::Store) = StoreFormTable;
            at(bil::Opcode::FillMemory) = FillMemoryFormTable;
            at(bil::Opcode::CopyMemory) = CopyMemoryFormTable;
            at(bil::Opcode::Extract) = ExtractFormTable;
            at(bil::Opcode::Insert) = InsertFormTable;
            at(bil::Opcode::ExtractLane) = ExtractLaneFormTable;
            at(bil::Opcode::InsertLane) = InsertLaneFormTable;
            at(bil::Opcode::FAdd) = FAddFormTable;
            at(bil::Opcode::FSub) = FSubFormTable;
            at(bil::Opcode::FMul) = FMulFormTable;
            at(bil::Opcode::FDiv) = FDivFormTable;
            at(bil::Opcode::FSqrt) = FSqrtFormTable;
            at(bil::Opcode::FRecip) = FRecipFormTable;
            at(bil::Opcode::FRSqrt) = FRSqrtFormTable;
            at(bil::Opcode::FMin) = FMinFormTable;
            at(bil::Opcode::FMax) = FMaxFormTable;
            at(bil::Opcode::VFAdd) = VFAddFormTable;
            at(bil::Opcode::VFSub) = VFSubFormTable;
            at(bil::Opcode::VFMul) = VFMulFormTable;
            at(bil::Opcode::VFDiv) = VFDivFormTable;
            at(bil::Opcode::VFSqrt) = VFSqrtFormTable;
            at(bil::Opcode::VRecip) = VRecipFormTable;
            at(bil::Opcode::VRSqrt) = VRSqrtFormTable;
            at(bil::Opcode::VMin) = VMinFormTable;
            at(bil::Opcode::VMax) = VMaxFormTable;
            at(bil::Opcode::VMinUnsigned) = VMinUnsignedFormTable;
            at(bil::Opcode::VMaxUnsigned) = VMaxUnsignedFormTable;
            at(bil::Opcode::VAdd) = VAddFormTable;
            at(bil::Opcode::VSub) = VSubFormTable;
            at(bil::Opcode::VMul) = VMulFormTable;
            at(bil::Opcode::VMulHigh) = VMulHighFormTable;
            at(bil::Opcode::VMulHighUnsigned) = VMulHighUnsignedFormTable;
            at(bil::Opcode::VMulAddPairs) = VMulAddPairsFormTable;
            at(bil::Opcode::VAddSaturate) = VAddSaturateFormTable;
            at(bil::Opcode::VAddSaturateUnsigned) = VAddSaturateUnsignedFormTable;
            at(bil::Opcode::VSubSaturate) = VSubSaturateFormTable;
            at(bil::Opcode::VSubSaturateUnsigned) = VSubSaturateUnsignedFormTable;
            at(bil::Opcode::VAverageUnsigned) = VAverageUnsignedFormTable;
            at(bil::Opcode::VSumAbsoluteDifferences) = VSumAbsoluteDifferencesFormTable;
            at(bil::Opcode::VCmpEqual) = VCmpEqualFormTable;
            at(bil::Opcode::VCmpGreater) = VCmpGreaterFormTable;
            at(bil::Opcode::VPackSigned) = VPackSignedFormTable;
            at(bil::Opcode::VPackUnsigned) = VPackUnsignedFormTable;
            at(bil::Opcode::VShiftLeft) = VShiftLeftFormTable;
            at(bil::Opcode::VShiftRight) = VShiftRightFormTable;
            at(bil::Opcode::VShiftRightArithmetic) = VShiftRightArithmeticFormTable;
            at(bil::Opcode::VIntToFloat) = VIntToFloatFormTable;
            at(bil::Opcode::VFloatToInt) = VFloatToIntFormTable;
            at(bil::Opcode::VFCmp) = VFCmpFormTable;
            at(bil::Opcode::VShuffle) = VShuffleFormTable;
            at(bil::Opcode::VUnpackLow) = VUnpackLowFormTable;
            at(bil::Opcode::VUnpackHigh) = VUnpackHighFormTable;
            at(bil::Opcode::SignMask) = SignMaskFormTable;
            at(bil::Opcode::VAnd) = VAndFormTable;
            at(bil::Opcode::VOr) = VOrFormTable;
            at(bil::Opcode::VXor) = VXorFormTable;
            at(bil::Opcode::VAndNot) = VAndNotFormTable;
            at(bil::Opcode::FNeg) = FNegFormTable;
            at(bil::Opcode::FAbs) = FAbsFormTable;
            at(bil::Opcode::FRound) = FRoundFormTable;
            at(bil::Opcode::FConvert) = FConvertFormTable;
            at(bil::Opcode::Bitcast) = BitcastFormTable;
            at(bil::Opcode::FRoundPrecision) = RoundPrecisionFormTable;
            at(bil::Opcode::Unspecified) = UnspecifiedFormTable;
            at(bil::Opcode::GetStateAt) = GetStateAtFormTable;
            at(bil::Opcode::SetStateAt) = SetStateAtFormTable;
            at(bil::Opcode::IntToFloat) = IntToFloatFormTable;
            at(bil::Opcode::FloatToInt) = FloatToIntFormTable;
            at(bil::Opcode::FCmpEqual) = FCmpEqualFormTable;
            at(bil::Opcode::FCmpLess) = FCmpLessFormTable;
            at(bil::Opcode::FCmpLessEqual) = FCmpLessEqualFormTable;
            at(bil::Opcode::FCmpUnordered) = FCmpUnorderedFormTable;
            at(bil::Opcode::Add) = AddFormTable;
            at(bil::Opcode::Sub) = SubFormTable;
            at(bil::Opcode::And) = AndFormTable;
            at(bil::Opcode::Or) = OrFormTable;
            at(bil::Opcode::Xor) = XorFormTable;
            at(bil::Opcode::Not) = NotFormTable;
            at(bil::Opcode::Neg) = NegFormTable;
            at(bil::Opcode::ZeroExtend) = ZeroExtendFormTable;
            at(bil::Opcode::Truncate) = TruncateFormTable;
            at(bil::Opcode::Equal) = EqualFormTable;
            at(bil::Opcode::NotEqual) = NotEqualFormTable;
            at(bil::Opcode::LessUnsigned) = LessUnsignedFormTable;
            at(bil::Opcode::LessEqualUnsigned) = LessEqualUnsignedFormTable;
            at(bil::Opcode::LessSigned) = LessSignedFormTable;
            at(bil::Opcode::LessEqualSigned) = LessEqualSignedFormTable;
            at(bil::Opcode::Select) = SelectFormTable;
            at(bil::Opcode::Mul) = MulFormTable;
            at(bil::Opcode::DivUnsigned) = DivUnsignedFormTable;
            at(bil::Opcode::DivSigned) = DivSignedFormTable;
            at(bil::Opcode::RemUnsigned) = RemUnsignedFormTable;
            at(bil::Opcode::RemSigned) = RemSignedFormTable;
            at(bil::Opcode::PopCount) = PopCountFormTable;
            at(bil::Opcode::LeadingZeros) = LeadingZerosFormTable;
            at(bil::Opcode::FromExtended) = FromExtendedFormTable;
            at(bil::Opcode::ToExtendedLow) = ToExtendedFormTable;
            at(bil::Opcode::ToExtendedHigh) = ToExtendedFormTable;
            at(bil::Opcode::ShiftLeft) = ShiftLeftFormTable;
            at(bil::Opcode::ShiftRight) = ShiftRightFormTable;
            at(bil::Opcode::ShiftRightArithmetic) = ShiftRightArithmeticFormTable;
            at(bil::Opcode::RotateLeft) = RotateLeftFormTable;
            at(bil::Opcode::RotateRight) = RotateRightFormTable;
            at(bil::Opcode::SignExtend) = SignExtendFormTable;
            at(bil::Opcode::AddCarry) = AddCarryFormTable;
            at(bil::Opcode::AddOverflow) = AddOverflowFormTable;
            at(bil::Opcode::SubBorrow) = SubBorrowFormTable;
            at(bil::Opcode::SubOverflow) = SubOverflowFormTable;
            at(bil::Opcode::FlagsOf) = FlagsOfFormTable;
            at(bil::Opcode::Condition) = ConditionFormTable;
            at(bil::Opcode::FlagBit) = FlagBitFormTable;
            at(bil::Opcode::FlagsBits) = FlagsBitsFormTable;
            at(bil::Opcode::FlagsFrom) = FlagsFromFormTable;
            return table;
        }

        constexpr FormTable Table = makeTable();
    }

    const FormTable& forms() noexcept
    {
        return Table;
    }
}
