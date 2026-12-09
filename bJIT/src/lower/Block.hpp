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
    // What a register holds. Virtual registers are of the first three; the rest are
    // registers only a host has.
    enum class RegisterClass : std::uint8_t
    {
        // Integers, up to 64 bits.
        General,
        // 128 bits: v128s, and f32s and f64s.
        Vector,
        // An x87 value, an f80.
        Float,
        // The host's flags.
        Flags,
        // What the host's vector arithmetic rounds by: MXCSR.
        VectorControl,
        // The x87 control word.
        FloatControl,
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
            RegisterClass::Float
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
    // a place.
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
        Memory
    };

    // Whether an instruction reads its operand or writes it. A memory operand's is of the
    // memory, not of the register that addresses it, which is read.
    enum class Access : std::uint8_t
    {
        Read,
        Write
    };

    // Size bytes at Displacement from the host register Base.
    struct Memory
    {
        HostRegister Base;
        std::int32_t Displacement = 0;
        std::uint8_t Size = 0;
    };

    struct Operand
    {
        OperandKind Kind = OperandKind::None;
        lower::Access Access = Access::Read;
        // Virtual: its number.
        std::uint32_t Virtual = 0;
        HostRegister Host;
        lower::Memory Memory;
    };

    constexpr Operand virtualOperand(std::uint32_t number, Access access) noexcept
    {
        return { .Kind = OperandKind::Virtual, .Access = access, .Virtual = number, .Host = {}, .Memory = {} };
    }

    constexpr Operand hostOperand(HostRegister host, Access access) noexcept
    {
        return { .Kind = OperandKind::Host, .Access = access, .Virtual = 0, .Host = host, .Memory = {} };
    }

    constexpr Operand memoryOperand(Memory memory, Access access) noexcept
    {
        return { .Kind = OperandKind::Memory, .Access = access, .Virtual = 0, .Host = {}, .Memory = memory };
    }

    enum class InstructionKind : std::uint8_t
    {
        // Operand 0 becomes operand 1: registers of one class, or one and memory.
        Copy,
        // Where a guest instruction's code starts: Detail is its entry in Block::Markers.
        Marker,
        // The generic form: runs an operation's interpreter handler. Detail is its entry in
        // Block::Calls; its operands are the operation's result, if it has one, then its
        // operands, all virtual.
        Call,
        // Leaves the block.
        Exit
    };

    // How an exit leaves.
    enum class ExitCode : std::uint8_t
    {
        // Through the dispatcher, as the handler that ended the block recorded.
        Recorded
    };

    enum class ExitCondition : std::uint8_t
    {
        Always,
        // Where the call right before it ended the block.
        Ended
    };

    constexpr std::uint32_t MaxOperandCount = 4;
    // Of Instruction::Operation: no bIL operation.
    constexpr std::uint32_t NoOperation = UINT32_MAX;

    struct Instruction
    {
        InstructionKind Kind = InstructionKind::Copy;
        // Of an exit.
        ExitCode Exit = ExitCode::Recorded;
        ExitCondition Condition = ExitCondition::Always;
        std::uint8_t OperandCount = 0;
        std::array<Operand, MaxOperandCount> Operands{};
        std::uint32_t Detail = 0;
        // The bIL operation it came from: for logs and dumps, never what a stage decides by.
        std::uint32_t Operation = NoOperation;
    };

    // A guest instruction in the block: At, the one after it at Next. A hooked one goes to
    // the hook stub there, and a watched one has a patch point; see Translator.
    struct Marker
    {
        Address At = 0;
        Address Next = 0;
        bool Hooked = false;
        bool Watched = false;
    };

    // An operation as the interpreter prepares it, but for its cells, which are the spill
    // slots of the call's operands.
    struct GenericCall
    {
        bil::Handler Run = nullptr;
        std::uint64_t Immediate = 0;
        std::uint32_t Auxiliary = 0;
        Address Source = 0;
    };

    struct Block
    {
        // The guest address the block starts at.
        Address Start = 0;
        std::vector<VirtualRegister> Registers;
        std::vector<Instruction> Instructions;
        std::vector<Marker> Markers;
        std::vector<GenericCall> Calls;
    };
}
