#pragma once

#include "bil/Block.hpp"
#include "lower/Block.hpp"
#include "lower/Builder.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace bjit::lower
{
    // A part of guest state that the execution stubs carry in a register of the host's: at
    // Register on a block's edges, and Size bytes at Offset in the thread's context
    // otherwise.
    struct Home
    {
        HostRegister Register;
        std::uint32_t Offset = 0;
        std::uint8_t Size = 0;
        // Whether the register holds the part and nothing else, zero above it, so that an
        // instruction may read the part where it is. One that does not is read and
        // written by copies only, which the host's encoder makes as the register needs.
        bool Whole = true;
    };

    // How many registers of a class a host may number, and the number of no home.
    constexpr std::size_t HostRegisterLimit = 32;
    constexpr std::uint8_t NoHomeIndex = 0xFF;
    // How many homes a host may have: each is a register of its own.
    constexpr std::size_t HomeLimit = RegisterClassCount * HostRegisterLimit;

    // Each register's number among homes, by its class and number, NoHomeIndex where it is
    // none: so that a host's description answers which home a register is at once.
    using HomeIndexTable = std::array<std::array<std::uint8_t, HostRegisterLimit>, RegisterClassCount>;

    constexpr HomeIndexTable homeIndexTable(std::span<const Home> homes) noexcept
    {
        HomeIndexTable table{};
        for (auto& numbers : table)
        {
            numbers.fill(NoHomeIndex);
        }
        for (std::size_t index = 0; index < homes.size(); index++)
        {
            table[static_cast<std::size_t>(homes[index].Register.Class)][homes[index].Register.Number] = static_cast<std::uint8_t>(index);
        }
        return table;
    }

    // What an instruction does with the host's flags: nothing, or it leaves them as its
    // result has them, or it reads them as the instruction before it that writes them left
    // them, or both.
    enum class FlagEffect : std::uint8_t
    {
        Leaves,
        Writes,
        Reads,
        ReadsAndWrites
    };

    constexpr bool readsFlags(FlagEffect effect) noexcept
    {
        return effect == FlagEffect::Reads || effect == FlagEffect::ReadsAndWrites;
    }

    constexpr bool writesFlags(FlagEffect effect) noexcept
    {
        return effect == FlagEffect::Writes || effect == FlagEffect::ReadsAndWrites;
    }

    // What an operand of a host instruction may be, a bit each: a register (virtual, or once
    // placed, the host's), memory, an immediate or a label. None of them, the default: any
    // but a label, which an operand is only where the instruction says so.
    using OperandKinds = std::uint8_t;

    constexpr OperandKinds RegisterKind = 1u << 0;
    constexpr OperandKinds MemoryKind = 1u << 1;
    constexpr OperandKinds ImmediateKind = 1u << 2;
    constexpr OperandKinds LabelKind = 1u << 3;
    constexpr OperandKinds AnyKind = 0;

    // An instruction of the host's, as the stages that are not the host's own know it: its
    // name, for dumps and logs, and what it does with each of its operands and the flags.
    struct HostInstruction
    {
        std::string_view Name;
        std::uint8_t OperandCount = 0;
        std::array<Access, MaxOperandCount> Accesses{};
        // The bits each operand is, where they are not the instruction's Width: zero where
        // they are.
        std::array<std::uint8_t, MaxOperandCount> Widths{};
        FlagEffect Flags = FlagEffect::Leaves;
        // What each operand may be.
        std::array<OperandKinds, MaxOperandCount> Kinds{};
        // Whether it reads the flags by one of the host's conditions, the instruction's
        // FlagCondition, whose name its own ends with.
        bool Conditional = false;
        // The class of the register each operand is, where it is one: general, but where
        // the instruction says otherwise.
        std::array<RegisterClass, MaxOperandCount> Classes{};
        // Of an instruction of the host's x87 stack: how many of the stack's registers it
        // takes off the top, and how many it leaves there after.
        std::uint8_t Popped = 0;
        std::uint8_t Pushed = 0;
        // Whether it may fault of its own, as a division does at a zero divisor or a
        // quotient past its width: it may name a landing, as an access to the guest's
        // memory must.
        bool Faults = false;

        constexpr std::uint8_t widthOf(std::uint32_t operand, std::uint8_t width) const noexcept
        {
            return Widths[operand] != 0 ? Widths[operand] : width;
        }
    };

    // A bit of a byte of the thread's context that is to become a value: the i1 in the
    // general register Value, at Bit of the byte. Or, where Value is NoRegister, the bit
    // at ImageBit of the general register Image, a flags image, Host::ImageFlags, or else
    // the constant Constant.
    struct StateBit
    {
        std::uint32_t Offset = 0;
        std::uint8_t Bit = 0;
        std::uint32_t Value = NoRegister;
        std::uint32_t Image = NoRegister;
        std::uint8_t ImageBit = 0;
        bool Constant = false;
    };

    // The fewest bits an instruction writes a general register with: a narrower write
    // would leave the register's other bits, which a virtual register holds as zero.
    constexpr std::uint8_t NarrowestRegisterWrite = 32;

    // How a host takes a bIL operation: whole, by a form of its own or the handler's call,
    // or expanded into simpler bIL first.
    enum class Legality : std::uint8_t
    {
        Whole,
        Expanded
    };

    // What the stages that are not a host's own know of the host they lower for. Each
    // host's is in its folder: amd64/Host.cpp.
    struct Host
    {
        std::string_view Name;
        // Its legality table, docs/semantics.md section 7: for the operation at index of
        // code, by its opcode, its type, for a flagsof its kind, and what its users read of
        // it. None where it takes every one whole.
        Legality (*Legal)(const bil::Block& code, std::uint32_t index) = nullptr;
        // The host's instructions, by their codes.
        std::span<const HostInstruction> Instructions;
        // The conditions its conditional instructions read the flags by, by their numbers:
        // the name of each.
        std::span<const std::string_view> Conditions;
        // How a condition is made a value: appends instructions that leave the flags and
        // make the general register value 1 where the flags say condition, 0 otherwise.
        // The flags are those of the flags register, or with none, as the instruction
        // before left them.
        void (*MakeValue)(Builder& out, std::uint32_t value, std::uint8_t condition, std::uint32_t flags, std::uint32_t operation) = nullptr;
        // And how such a value is read as a condition again: appends the instruction
        // after which the flags say ValueSet where the general register value is not
        // zero.
        void (*TestValue)(Builder& out, std::uint32_t value, std::uint32_t operation) = nullptr;
        std::uint8_t ValueSet = 0;
        // And the flags whole: appends the instructions that make the general register
        // value hold the flags register, as the flags still are it there; and those after
        // which the flags are what value holds again, as the flags register, where one is
        // named, from there.
        void (*MakeFlags)(Builder& out, std::uint32_t value, std::uint32_t flags, std::uint32_t operation) = nullptr;
        void (*RestoreFlags)(Builder& out, std::uint32_t value, std::uint32_t flags, std::uint32_t operation) = nullptr;
        // And the flags' image: appends the instructions that make the general register
        // value hold the flags register's bits at ImageBits, each ImageShift above its
        // bit in bil::Flag's numbering, its other bits anything, as the flags still are
        // it there; read and never made the flags again, and the flags left as they are.
        // A host without it has no images, Demand::Imaged.
        void (*ImageFlags)(Builder& out, std::uint32_t value, std::uint32_t flags, std::uint32_t operation) = nullptr;
        std::uint64_t ImageBits = 0;
        std::uint8_t ImageShift = 0;
        // The guest's status flags, which a slot of bil::Type::Flags is: in the host's
        // flags at the block's edges, as the stubs carry them, and else in the context's
        // bits at the slot's offset, the others there the guest's own too. Appends the
        // instructions after which the flags register is the context's status flags, and
        // those that write the flags register's to the context.
        void (*LoadStatus)(Builder& out, std::uint32_t offset, std::uint32_t flags, std::uint32_t operation) = nullptr;
        void (*StoreStatus)(Builder& out, std::uint32_t offset, std::uint32_t flags, std::uint32_t operation) = nullptr;
        // The instruction, of no code, after which a flags register is the flags the
        // block was entered with; and the one before a linked exit, which reads a flags
        // register whole.
        std::uint16_t EnterFlags = 0;
        std::uint16_t LeaveFlags = 0;
        // How bits of one byte of the context are written at once: appends the
        // instructions after which each of bits, all of the byte at offset, holds its
        // value, and the byte's other bits what they held.
        void (*WriteBits)(Builder& out, std::uint32_t offset, std::span<const StateBit> bits, std::uint32_t operation) = nullptr;
        // The condition the flags say exactly where they do not say condition.
        std::uint8_t (*Opposite)(std::uint8_t condition) = nullptr;
        // How the instructions of x87 values become the host's, in a placed block, where
        // each value is a spill slot: every such instruction of the block's is replaced
        // by those of the host's x87 stack, which is empty before each and after. The
        // block has slots spill slots, and one more after for each this adds, which hold
        // nothing between two instructions. None where the host has no instruction of x87
        // values.
        void (*Stack)(Block& block, std::uint32_t& slots, bool exchangedInContext) = nullptr;
        // How many registers the host's x87 stack has.
        std::uint8_t StackDepth = 0;
        // For each register class, the registers an instruction's operands are in while it
        // runs where their virtual registers are in spill slots, in the operands' order:
        // none of them holds anything between two instructions.
        std::array<std::span<const HostRegister>, RegisterClassCount> Temporaries;
        // The register that holds the thread's context.
        HostRegister Context;
        // The register an exit to a computed guest address finds the address in: no home,
        // and no temporary. A copy leaves it there, and it holds until an instruction
        // that is not a copy.
        HostRegister ExitTarget;
        // The register translated code keeps the map of the guest's write marks in, where
        // the host keeps one, see translate/amd64/WriteMarks.hpp: no home and no temporary, and
        // loaded again after each of the host's calls, which change it.
        std::optional<HostRegister> MarkMap;
        // In the order they are stored to the context, and loaded from it in reverse. The
        // guest's flags are none of them: Cover keeps the status flags, see LoadStatus.
        std::span<const Home> Homes;
        // Homes' numbers by register, homeIndexTable's of Homes.
        HomeIndexTable HomeIndex{};
        // The control registers, and where the context has the values host code runs with,
        // rather than the guest's.
        Home VectorControl;
        Home FloatControl;
        // Whether a call of the host's functions, by the platform's convention, may change
        // the register: what holds a value across one is in a register it does not, or
        // stored before the call and loaded after it.
        bool (*Clobbered)(HostRegister reg) = nullptr;
        // A register's name, for dumps and logs.
        std::string_view (*RegisterName)(HostRegister reg) = nullptr;
    };

    // The number of the home reg is among the host's, or NoHomeIndex.
    constexpr std::uint8_t homeIndex(const Host& host, HostRegister reg) noexcept
    {
        return reg.Number < HostRegisterLimit ? host.HomeIndex[static_cast<std::size_t>(reg.Class)][reg.Number] : NoHomeIndex;
    }

    // A host instruction's name, for dumps and logs: a conditional one's ends with its
    // condition's. Short of the host's, what it is not is told by number.
    inline std::string nameOf(const Host& host, const Instruction& instruction)
    {
        if (instruction.Code >= host.Instructions.size())
        {
            return "unknown" + std::to_string(instruction.Code);
        }
        const HostInstruction& known = host.Instructions[instruction.Code];
        std::string name(known.Name);
        if (known.Conditional)
        {
            name += instruction.FlagCondition < host.Conditions.size() ? std::string(host.Conditions[instruction.FlagCondition]) : "unknown" + std::to_string(instruction.FlagCondition);
        }
        return name;
    }
}
