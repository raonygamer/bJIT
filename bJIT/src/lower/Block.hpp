#pragma once

#include "bil/Interpreter.hpp"
#include "bil/Type.hpp"

#include <bjit/Memory.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

// A block in the lowering's form: instructions over virtual registers, which the stages
// between bIL and host code exchange. See docs/lowering.md.
namespace bjit::lower
{
    // What a register holds. Virtual registers are of the first four; the rest are
    // registers only a host has.
    enum class RegisterClass : std::uint8_t
    {
        // Integers, up to 64 bits.
        General,
        // 128 bits: v128s, and f32s and f64s.
        Vector,
        // An x87 value, an f80.
        Float,
        // The host's flags. A virtual one, a flags register, is the flags as one
        // instruction of the block left them: no place of its own, only what the
        // instructions that read a condition name, for Settle to have them read it where
        // the host's flags still are that, or from a value where they are not.
        Flags,
        // What the host's vector arithmetic rounds by: MXCSR.
        VectorControl,
        // The x87 control word.
        FloatControl,
        // The host's x87 stack as one: all its registers, which are empty and which is
        // the top. A part of guest state where the guest's stack is kept in it.
        FloatStack,
        Count
    };

    constexpr std::size_t RegisterClassCount = static_cast<std::size_t>(RegisterClass::Count);

    // The class of the virtual register a bIL value of type is in.
    constexpr RegisterClass classOf(bil::Type type) noexcept
    {
        constexpr RegisterClass ClassTable[bil::TypeCount] = {
            RegisterClass::General,
            RegisterClass::General,
            RegisterClass::General,
            RegisterClass::General,
            RegisterClass::General,
            RegisterClass::Vector,
            RegisterClass::Vector,
            RegisterClass::Vector,
            RegisterClass::Float,
            RegisterClass::Flags
        };
        return ClassTable[static_cast<std::size_t>(type)];
    }

    // A register of the host's, by its number in its class as the host description has it.
    struct HostRegister
    {
        RegisterClass Class = RegisterClass::General;
        std::uint8_t Number = 0;

        friend bool operator==(HostRegister, HostRegister) = default;
    };

    // A register of the block's own, numbered in Block::Registers, which allocation gives
    // a place. A general one holds its value zero-extended from its type's width to the
    // register's 64 bits, as the interpreter's cells do, so that a spill slot is a cell
    // whichever instruction wrote it. It does where an operation's instructions end:
    // among them, the register they compute may hold bits above its type's until one
    // drops them.
    struct VirtualRegister
    {
        RegisterClass Class = RegisterClass::General;
        // The type of the bIL value it holds.
        bil::Type Type = bil::Type::I32;
    };

    enum class OperandKind : std::uint8_t
    {
        None,
        Virtual,
        Host,
        Memory,
        // A constant, in the instruction itself.
        Immediate,
        // A spill slot of the block's frame, by its number: where Placement has a virtual
        // register that is in no register of the host's.
        Slot,
        // A label of the block's, by its number: where a host instruction that jumps goes
        // on. It is after the instruction.
        Label
    };

    constexpr std::size_t OperandKindCount = 7;

    // Whether an instruction reads its operand, writes it, or reads it and then writes it.
    // A memory operand's is of the memory, not of the register that addresses it, which is
    // read, and before the instruction writes any register.
    enum class Access : std::uint8_t
    {
        Read,
        Write,
        ReadWrite
    };

    constexpr bool reads(Access access) noexcept
    {
        return access != Access::Write;
    }

    constexpr bool writes(Access access) noexcept
    {
        return access != Access::Read;
    }

    // A register that addresses memory: one of the host's, or one of the block's own, by
    // its number, which Placement gives a place as it does an operand's.
    struct AddressRegister
    {
        bool Virtual = false;
        HostRegister Host;
        std::uint32_t Number = 0;
    };

    // Size bytes at Displacement from Base. An instruction reads the register that
    // addresses its memory, whatever it does with the memory.
    struct Memory
    {
        AddressRegister Base;
        std::int32_t Displacement = 0;
        std::uint8_t Size = 0;
        // Whether it is the guest's memory: Base then holds an i32, and the guest address
        // is it shifted left by Scale, 0 to 3 bits, plus Added's i32 where it Adds one,
        // plus Displacement, wrapping at 4 GB as the i386's addresses do; the host reaches
        // the memory by the guest's base. An access may fault, and its instruction names
        // the landing it goes on at.
        bool Guest = false;
        std::uint8_t Scale = 0;
        // Of the host's memory, Adds has Added's 64 bits shifted left by Scale, 0 to 3
        // bits, added to Base's.
        bool Adds = false;
        AddressRegister Added;
        // Of the guest's memory: whether its address is Displacement alone, below 2 GB,
        // which no register addresses, Base none.
        bool Absolute = false;
    };

    // The registers that address the memory, Base but where it is absolute and Added
    // where it adds one, each given to visit.
    template <typename Visit>
    constexpr void forEachAddressing(const Memory& memory, Visit&& visit)
    {
        if (!memory.Absolute)
        {
            visit(memory.Base);
        }
        if (memory.Adds)
        {
            visit(memory.Added);
        }
    }

    template <typename Visit>
    constexpr void forEachAddressing(Memory& memory, Visit&& visit)
    {
        if (!memory.Absolute)
        {
            visit(memory.Base);
        }
        if (memory.Adds)
        {
            visit(memory.Added);
        }
    }

    // The most registers of the block's own an instruction names: each operand's, and the
    // second of a memory operand that adds one.
    constexpr std::uint32_t MaxNamedCount = 5;

    constexpr Memory hostMemory(HostRegister base, std::int32_t displacement, std::uint8_t size) noexcept
    {
        return { .Base = { .Virtual = false, .Host = base, .Number = 0 }, .Displacement = displacement, .Size = size, .Guest = false, .Scale = 0, .Adds = false, .Added = {}, .Absolute = false };
    }

    constexpr Memory virtualMemory(std::uint32_t base, std::int32_t displacement, std::uint8_t size) noexcept
    {
        return { .Base = { .Virtual = true, .Host = {}, .Number = base }, .Displacement = displacement, .Size = size, .Guest = false, .Scale = 0, .Adds = false, .Added = {}, .Absolute = false };
    }

    // The host's size bytes at the host register base plus the block's register added,
    // all 64 bits of it, shifted left by scale bits, plus displacement.
    constexpr Memory indexedMemory(HostRegister base, std::uint32_t added, std::uint8_t scale, std::int32_t displacement, std::uint8_t size) noexcept
    {
        return { .Base = { .Virtual = false, .Host = base, .Number = 0 }, .Displacement = displacement, .Size = size, .Guest = false, .Scale = scale, .Adds = true, .Added = { .Virtual = true, .Host = {}, .Number = added }, .Absolute = false };
    }

    // The guest's size bytes at the address the block's register holds, or at that
    // register shifted left by scale bits plus displacement, in 32 bits.
    constexpr Memory guestMemory(std::uint32_t address, std::uint8_t size, std::int32_t displacement = 0, std::uint8_t scale = 0) noexcept
    {
        return { .Base = { .Virtual = true, .Host = {}, .Number = address }, .Displacement = displacement, .Size = size, .Guest = true, .Scale = scale, .Adds = false, .Added = {}, .Absolute = false };
    }

    // The guest's size bytes at the address, below 2 GB, which no register holds.
    constexpr Memory absoluteMemory(std::uint32_t address, std::uint8_t size) noexcept
    {
        Memory memory = guestMemory(0, size, static_cast<std::int32_t>(address), 0);
        memory.Absolute = true;
        return memory;
    }

    // The guest's size bytes at the block's register scaled shifted left by scale bits,
    // plus the register added, plus displacement, in 32 bits.
    constexpr Memory guestMemory(std::uint32_t scaled, std::uint8_t scale, std::uint32_t added, std::uint8_t size, std::int32_t displacement) noexcept
    {
        Memory memory = guestMemory(scaled, size, displacement, scale);
        memory.Adds = true;
        memory.Added = { .Virtual = true, .Host = {}, .Number = added };
        return memory;
    }

    struct Operand
    {
        OperandKind Kind = OperandKind::None;
        lower::Access Access = Access::Read;
        // Virtual: its number.
        std::uint32_t Virtual = 0;
        HostRegister Host;
        lower::Memory Memory;
        std::int64_t Immediate = 0;
        // Slot: its number.
        std::uint32_t Slot = 0;
        // Label: its number.
        std::uint32_t Label = 0;
    };

    constexpr Operand virtualOperand(std::uint32_t number, Access access) noexcept
    {
        return { .Kind = OperandKind::Virtual, .Access = access, .Virtual = number, .Host = {}, .Memory = {}, .Immediate = 0, .Slot = 0, .Label = 0 };
    }

    constexpr Operand hostOperand(HostRegister host, Access access) noexcept
    {
        return { .Kind = OperandKind::Host, .Access = access, .Virtual = 0, .Host = host, .Memory = {}, .Immediate = 0, .Slot = 0, .Label = 0 };
    }

    constexpr Operand memoryOperand(Memory memory, Access access) noexcept
    {
        return { .Kind = OperandKind::Memory, .Access = access, .Virtual = 0, .Host = {}, .Memory = memory, .Immediate = 0, .Slot = 0, .Label = 0 };
    }

    constexpr Operand immediateOperand(std::int64_t value) noexcept
    {
        return { .Kind = OperandKind::Immediate, .Access = Access::Read, .Virtual = 0, .Host = {}, .Memory = {}, .Immediate = value, .Slot = 0, .Label = 0 };
    }

    constexpr Operand slotOperand(std::uint32_t slot, Access access) noexcept
    {
        return { .Kind = OperandKind::Slot, .Access = access, .Virtual = 0, .Host = {}, .Memory = {}, .Immediate = 0, .Slot = slot, .Label = 0 };
    }

    constexpr Operand labelOperand(std::uint32_t label) noexcept
    {
        return { .Kind = OperandKind::Label, .Access = Access::Read, .Virtual = 0, .Host = {}, .Memory = {}, .Immediate = 0, .Slot = 0, .Label = label };
    }

    enum class InstructionKind : std::uint8_t
    {
        // Operand 0 becomes operand 1: registers of one class, or one and memory.
        Copy,
        // Where a guest instruction's code starts: Detail is its entry in Block::Markers.
        Marker,
        // The generic form: runs an operation's interpreter handler. Detail is its entry in
        // Block::Calls; its operands are the operation's result, if it has one, then its
        // operands, all virtual, or once placed, all spill slots.
        Call,
        // Leaves the block.
        Exit,
        // An instruction of the host's: Code is the host's code for it, by which the host
        // description tells its name and what it does with its operands, and Width the bits
        // it works on, none where its operands are only labels. One with a label among
        // its operands may go on there, and at the next instruction otherwise. A
        // conditional one does what it does where the flags say its FlagCondition.
        Host,
        // A place in the block that instructions before it go to: Detail is its number
        // among the block's labels. The instruction before it falls into it, unless that
        // is an exit always taken.
        Label
    };

    constexpr std::size_t InstructionKindCount = 6;

    // How an exit leaves.
    enum class ExitCode : std::uint8_t
    {
        // Through the dispatcher, as the handler that ended the block recorded.
        Recorded,
        // Through the dispatcher, with the stop already the thread's: where a fault's
        // landing leaves, the fault handler having recorded the fault.
        Stopped,
        // To the block at the guest address Detail, by a jump that leads through the
        // dispatcher until the dispatcher links it to that block's code. Guest state is
        // where the boundary has it at a linked exit, as the next block is entered with
        // it.
        Linked,
        // To the block at the guest address the host's exit target register holds, found
        // in the table of the blocks that indirect branches reach, or through the
        // dispatcher where the table has none for it. Guest state is as at a linked exit.
        Indirect,
        // Through the dispatcher, to the guest address Detail, which nothing links.
        Dispatched,
        // Through the dispatcher, with the thread stopped as Block::Stops' entry Detail
        // says: where an operation of the block's stops it.
        Stop,
        // To the block at the guest address Detail as a linked exit goes, by the host's
        // call, so that the guest's return is the host's, which the processor predicts.
        // The return comes back after it with the guest address it returns to in the
        // host's exit target register: the block goes on at Instruction::Returns by a
        // linked jump where that is the address, and to the address as an exit to a
        // computed address goes otherwise. Guest state is as at a linked exit, both ways.
        Call,
        // As Call, to the address the host's exit target register holds, found as an exit
        // to a computed address finds it.
        CallIndirect,
        // To the address the host's exit target register holds, by the host's return: to
        // where the call that made the return frame comes back, or to the stubs' sentinel,
        // which goes on as an exit to a computed address. Guest state is as at a linked
        // exit.
        Return,
        // A fault's landing, with the stop already the thread's: through the stubs' exit,
        // which stores guest state from where a linked exit has it, and the status flags
        // from the host's where Detail is one. The encoder writes none of it where it is
        // all of the landing: the fault handler goes on at the stub itself.
        Faulted
    };

    constexpr std::size_t ExitCodeCount = 10;

    enum class ExitCondition : std::uint8_t
    {
        Always,
        // Where the call right before it ended the block.
        Ended
    };

    constexpr std::uint32_t MaxOperandCount = 4;
    // Of Instruction::Operation: no bIL operation.
    constexpr std::uint32_t NoOperation = UINT32_MAX;
    // Of Instruction::Landing: no label.
    constexpr std::uint32_t NoLabel = UINT32_MAX;
    // No register of the block's.
    constexpr std::uint32_t NoRegister = UINT32_MAX;

    struct Instruction
    {
        InstructionKind Kind = InstructionKind::Copy;
        // Of an exit.
        ExitCode Exit = ExitCode::Recorded;
        ExitCondition Condition = ExitCondition::Always;
        std::uint8_t OperandCount = 0;
        // Of a host instruction; and of a copy between two of the host's general
        // registers, NarrowestRegisterWrite where the value is no wider, which writes the
        // register's other bits zero: none where it is of the register whole.
        std::uint8_t Width = 0;
        // Of a host instruction that reads the flags by a condition: which of the host's,
        // by its number there.
        std::uint8_t FlagCondition = 0;
        // Of an exit through the dispatcher, Stopped, Dispatched and Stop: the guest's
        // status flags are in the host's, which the stubs' leave stores.
        bool StatusLeft = false;
        std::uint16_t Code = 0;
        std::array<Operand, MaxOperandCount> Operands{};
        std::uint32_t Detail = 0;
        // Of an exit by a call, ExitCode::Call and CallIndirect: the guest address its
        // return goes on at.
        Address Returns = 0;
        // The bIL operation it came from: for logs and dumps, never what a stage decides by.
        std::uint32_t Operation = NoOperation;
        // Of a host instruction that accesses the guest's memory: the label, after it,
        // that the block goes on at where the access faults. The fault is the thread's
        // stop by then, and nothing the instruction writes is written.
        std::uint32_t Landing = NoLabel;
        // Of a host instruction that writes the flags: the flags register that is the
        // flags as it leaves them, where a form gave them one.
        std::uint32_t FlagsWritten = NoRegister;
        // Of a conditional instruction: the flags register it reads its condition of,
        // whatever the host's flags hold where it is until the block is settled. With
        // none, it reads them as the instruction before it left them.
        std::uint32_t FlagsRead = NoRegister;
    };

    // Whether the instruction is a copy of the host's floating-point stack as one, to the
    // context or from it: the stack holds none of the block's values there.
    constexpr bool movesStack(const Instruction& instruction) noexcept
    {
        const auto isStack = [](const Operand& operand)
        {
            return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::FloatStack;
        };
        return instruction.Kind == InstructionKind::Copy && (isStack(instruction.Operands[0]) || isStack(instruction.Operands[1]));
    }

    // A guest instruction in the block: At, the one after it at Next. A hooked one goes to
    // the hook stub there, and a watched one has a patch point; see Translator.
    struct Marker
    {
        Address At = 0;
        Address Next = 0;
        bool Hooked = false;
        bool Watched = false;
        // Whether the context's EIP becomes At there. What reads it finds its
        // instruction's: a hook, what is written over a patch point, and a handler, which
        // may fault or end the block. A fault of the block's own code has its address from
        // the fault's site, and an exit stores where it goes. Plain, every marker stores.
        bool Stored = true;
        // Where the translation plans its stores' marks as the direct translator's
        // MarkPlan does, across the blocks of its calls: whether the instruction's store
        // marks the pages it writes itself, or a later store does, or it marks a span,
        // those of [its address plus SpanFirst, that plus SpanSize). Unplanned, Demand
        // gathers each block's stores itself.
        enum class Marking : std::uint8_t
        {
            Unplanned,
            Own,
            Later,
            Span
        };
        Marking Marks = Marking::Unplanned;
        std::int32_t SpanFirst = 0;
        std::int32_t SpanSize = 0;
    };

    // An operation as the interpreter prepares it, but for its cells, which are the spill
    // slots of the call's operands.
    struct GenericCall
    {
        bil::Handler Run = nullptr;
        std::uint64_t Immediate = 0;
        std::uint32_t Auxiliary = 0;
        Address Source = 0;
        // Whether the handler runs with the host's own values in the control registers,
        // which FloatControl loads before the call. One that does not computes integers
        // alone, whatever the registers hold.
        bool HostControls = true;
    };

    // A stop of the thread's that an exit of the block's makes: why, which fault where it
    // is one, and the guest instruction it is at.
    struct StopRecord
    {
        StopReason Reason = StopReason::None;
        FaultKind Fault = FaultKind::AccessViolation;
        Address Source = 0;
    };

    // Of Truth::Condition: no condition, the general register holds the flags whole, as
    // Host::MakeFlags makes it.
    constexpr std::uint8_t WholeFlags = UINT8_MAX;

    // A general register that holds what a flags register says by a condition of the
    // host's: 1 where it says so, 0 otherwise, from where the flags register is left.
    struct Truth
    {
        std::uint32_t Flags = NoRegister;
        std::uint8_t Condition = 0;
        std::uint32_t Value = NoRegister;
    };

    struct Block
    {
        // The guest address the block starts at.
        Address Start = 0;
        std::vector<VirtualRegister> Registers;
        std::vector<Instruction> Instructions;
        std::vector<Marker> Markers;
        std::vector<GenericCall> Calls;
        std::vector<StopRecord> Stops;
        // The conditions that are in a register too, each once.
        std::vector<Truth> Truths;
        // How many labels it has, numbered from 0.
        std::uint32_t LabelCount = 0;
    };
}
