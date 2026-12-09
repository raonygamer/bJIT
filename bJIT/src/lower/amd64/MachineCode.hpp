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
            // Guest instruction Instruction starts: its entry in the code map, and its hook
            // and patch point where it has them. Guest state is at its homes where it has
            // either, and the code after it may change all of it.
            Begin,
            // Guest instruction Instruction, given the generic lowering (the per-instruction one),
            // guest state at its homes before and after.
            GenericLowering,
            // Before a store of Immediate bytes at the guest address in Operands[0]: the
            // pages it writes, in R11 and R8; after it, their marks.
            PreparePages,
            MarkPages,
            // After a repeated string instruction that stored elements of Immediate bytes
            // from the guest address R11D held before it: the marks of the pages from there
            // to the one in Operands[0], where it stopped.
            MarkRange,
            // Id, FPREM or FPREM1, repeated until its remainder is complete: until C2 of the
            // status word, which it stores at Operands[0], is clear. The host's x87 only.
            Remainder,
            // Ways out, guest state at its homes: as Translation's, to Target, and for
            // Branch to Other where Condition does not hold. Indirect and Return go to the
            // guest address in R14D; Call to it where it has no Target, its return to
            // Other; Stop for StopReason Immediate at Source. CountBranch goes to the guest
            // address Immediate where ECX is zero, and is otherwise Branch, or Jump where
            // Target is Other.
            Jump,
            Branch,
            CountBranch,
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
        // The host register it would best be in: the home of the guest register it is
        // written to, or none.
        std::uint8_t Hint = 0xFF;
    };

    struct MachineBlock
    {
        std::vector<MachineInstruction> Code;
        std::vector<VirtualRegister> Registers;
        // The host registers that hold guest state where the block starts.
        RegisterMask Homes = 0;

        void clear()
        {
            Code.clear();
            Registers.clear();
        }
    };
}
