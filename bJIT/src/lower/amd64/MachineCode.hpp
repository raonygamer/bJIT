#pragma once

#include <bjit/Execution.hpp>
#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <array>
#include <cstdint>
#include <vector>

// A block's host code as selection writes it: host instructions whose operands are AsmJit's,
// their registers virtual where the allocator places them and physical where an instruction
// needs that one. See docs/bil-proposal.md, "amd64 back end".
//
// A physical register is written only by a Copy into it or by an instruction that names it,
// and read by the instruction after that needs it; between the two, the allocator keeps
// virtual registers out of it. Code the allocator adds moves values with MOV alone, so the
// flags are always what the selected instructions left.
namespace bjit::lower::amd64
{
    enum class RegisterClass : std::uint8_t
    {
        General,
        Vector
    };

    // A mask of host registers: general registers by their numbers, vector ones from bit 16.
    using RegisterMask = std::uint32_t;

    constexpr RegisterMask maskOf(const asmjit::Reg& reg) noexcept
    {
        return reg.is_vec() ? 1u << (16 + reg.id()) : 1u << reg.id();
    }

    struct MachineInstruction
    {
        enum class Kind : std::uint8_t
        {
            // Host instruction Id on Operands.
            Instruction,
            // Operands[0] becomes Operands[1], registers of one class, either of them
            // virtual or physical: nothing where both share a host register.
            Copy,
            // Title instruction Instruction starts: its entry in the code map, and its hook
            // and patch point where it has them. Title state is at its homes where it has
            // either, and the code after it may change all of it.
            Begin,
            // Title instruction Instruction, run as the per-instruction lowering runs it,
            // title state at its homes before and after.
            Native,
            // Title instruction Instruction as the host's own encoding, with Operands, as
            // many as Count, in place of its operands that are general registers or memory:
            // bit i of Immediate says that it reads operand i, bit 4 + i that it writes it.
            Encoded,
            // Before a store of Immediate bytes at the title address in Operands[0]: the
            // pages it writes, in R11 and R8; after it, their marks.
            PreparePages,
            MarkPages,
            // After a repeated string instruction that stored elements of Immediate bytes
            // from the title address R11D held before it: the marks of the pages from there
            // to the one in Operands[0], where it stopped.
            MarkRange,
            // Ways out, title state at its homes: as Translation's, to Target, and for
            // Branch to Other where Condition does not hold. Indirect and Return go to the
            // title address in R14D; Call to it where it has no Target, its return to
            // Other; Stop for StopReason Immediate at Source.
            Jump,
            Branch,
            Exit,
            Indirect,
            Call,
            Return,
            Stop
        };

        Kind What = Kind::Instruction;
        asmjit::InstId Id = asmjit::x86::Inst::kIdNone;
        // Its prefixes, such as REP.
        asmjit::InstOptions Options = asmjit::InstOptions::kNone;
        std::array<asmjit::Operand, 4> Operands{};
        std::uint8_t Count = 0;
        // Host registers it reads and writes besides its operands.
        RegisterMask Reads = 0;
        RegisterMask Writes = 0;
        asmjit::x86::CondCode Condition = asmjit::x86::CondCode::kE;
        bool HasTarget = true;
        Address Source = 0;
        Address Target = 0;
        Address Other = 0;
        std::uint64_t Immediate = 0;
        std::uint32_t Instruction = 0;
    };

    struct VirtualRegister
    {
        RegisterClass Class = RegisterClass::General;
        // The host register it would best be in: the home of the title register it is
        // written to, or none.
        std::uint8_t Hint = 0xFF;
    };

    struct MachineBlock
    {
        std::vector<MachineInstruction> Code;
        std::vector<VirtualRegister> Registers;
        // The host registers that hold title state where the block starts.
        RegisterMask Homes = 0;

        void clear()
        {
            Code.clear();
            Registers.clear();
        }
    };
}
