#pragma once

#include "bil/Block.hpp"
#include "lower/amd64/MachineCode.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

// A whole block of bIL, after Magnum's passes, into host instructions on virtual registers:
// see docs/bil-proposal.md, "amd64 back end".
//
// Title registers are values like any other within the block: a getstate the passes left
// is the value at the block's start, or after a barrier, which a copy takes from its home,
// and a setstate makes a value the slot's current one, which a copy puts home where the
// block leaves, at a barrier and before an instruction run natively. Patterns take trees
// of ops into host instructions as the per-instruction selector's do.
//
// RFLAGS holds the title's flags: each title instruction's host code leaves the flags it
// writes as the title's instruction does, and code the allocator adds leaves them alone.
// Where a host instruction sets a flag the title's does not, or not to the same value,
// that flag must not be read before it is written again; selection tracks which value
// RFLAGS holds for each flag, and where one is read or must be home that RFLAGS does not
// hold, it fails, naming the title instruction whose code changed it.
namespace bjit::lower::amd64
{
    inline constexpr std::uint8_t NoSlot = 0xFF;

    // An operand of a title instruction run as the host's own instruction.
    struct HostOperand
    {
        enum class Kind : std::uint8_t
        {
            // As the instruction has it: a vector, MMX or x87 register, which hold the
            // title's in the host's, an immediate, or a register in its home; for a string
            // instruction, Fixed, through the homes of the title registers it uses.
            Fixed,
            // Width bits of the title register in Slot, from bit 0.
            TitleRegister,
            // Size bytes of title memory at Base + Index << Shift + Displacement, Base and
            // Index title registers' slots or NoSlot.
            Memory
        };

        Kind What = Kind::Fixed;
        asmjit::Operand Fixed{};
        std::uint8_t Slot = NoSlot;
        std::uint8_t Width = 32;
        std::uint8_t Base = NoSlot;
        std::uint8_t Index = NoSlot;
        std::uint8_t Shift = 0;
        std::uint32_t Displacement = 0;
        std::uint32_t Size = 0;
        bool Reads = false;
        bool Writes = false;
    };

    // A title instruction run as the host's own of the same kind, its general registers and
    // addresses the block's values: SSE, MMX and x87 instructions, whose state the host's
    // registers hold, and string instructions.
    struct HostInstruction
    {
        // The host's instruction, for string instructions; none for the others, which run
        // as their own encoding with their general registers and memory operands the
        // block's.
        asmjit::InstId Id = asmjit::x86::Inst::kIdNone;
        asmjit::InstOptions Options = asmjit::InstOptions::kNone;
        std::array<HostOperand, 4> Operands{};
        std::uint8_t Count = 0;
        // The title registers it uses in their homes, by slot bit: read, written, and those
        // its memory operands address, which based addressing adds the base to for it.
        std::uint8_t HomeReads = 0;
        std::uint8_t HomeWrites = 0;
        std::uint8_t Rebased = 0;
        // The title flags it reads and writes, as barriers name slots.
        std::uint64_t FlagsRead = 0;
        std::uint64_t FlagsWritten = 0;
        // A string instruction that stores elements of ElementSize bytes at EDI, Repeated
        // or once.
        bool Stores = false;
        bool Repeated = false;
        std::uint32_t ElementSize = 0;
        // The address after it, where the block goes on where its ops end it.
        Address Next = 0;
    };

    struct BlockInstruction
    {
        Address Source = 0;
        // A hook or watch runs before it, with title state at its homes.
        bool Barrier = false;
        // It is run as the per-instruction lowering runs it; its ops are between barriers.
        bool Native = false;
        // It is run as Host; its ops are between barriers that name no general register or
        // status flag.
        bool Hosted = false;
        HostInstruction Host{};
    };

    // Whether the block selector may take the title instruction whose ops are block.Ops[first]
    // up to end, as lifted: every op is of a kind it has patterns for.
    bool selectable(const bil::Block& block, std::uint32_t first, std::uint32_t end) noexcept;

    // Selects block, whose ops come from instructions, into code; bmi2, whether the host has
    // BMI2. Where it cannot, returns the index of the instruction to run natively instead.
    std::optional<std::uint32_t> selectBlock(const bil::Block& block, std::span<const BlockInstruction> instructions, bool based, bool bmi2, MachineBlock& code);
}
