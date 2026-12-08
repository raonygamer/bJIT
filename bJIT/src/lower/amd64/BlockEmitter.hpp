#pragma once

#include "lower/amd64/InstructionLowering.hpp"
#include "lower/amd64/MachineCode.hpp"

#include <bjit/Memory.hpp>

#include <cstdint>
#include <expected>
#include <span>

// A block's machine code into host code: its virtual registers given host registers by a
// linear scan, as it emits.
//
// The block is straight-line code with ways out, so a register's life is from its write to
// its last read. Registers go to the host registers their hints name where those are free,
// any other free one otherwise, and to the context's value cells where none is; a value
// another must make way for moves to a free register or a cell. Code the allocator adds is
// MOV alone, which leaves the flags as they are.
namespace bjit::lower::amd64
{
    // What a block is lowered into: Translation's, and its title instructions.
    class BlockTranslation : public Translation
    {
    public:
        // Title instruction index starts here: its entry in the code map, and its hook and
        // patch point where it has them.
        virtual void begin(std::uint32_t index) = 0;
        // Runs title instruction index as the per-instruction lowering runs it.
        virtual Outcome native(std::uint32_t index) = 0;
        // Emits title instruction index as the host's own encoding, with operands in place
        // of its operands that are general registers or memory.
        virtual void encode(std::uint32_t index, std::span<const asmjit::Operand> operands) = 0;
    };

    // Emits code into translation. next is the address after the block's last instruction;
    // continues, whether the translation's code may go on there. Where code holds more
    // values at once than the context has cells for, emits nothing and returns the index of
    // the title instruction to run natively instead.
    std::expected<Outcome, std::uint32_t> emitBlock(BlockTranslation& translation, const MachineBlock& code, bool based, Address next, bool continues);
}
