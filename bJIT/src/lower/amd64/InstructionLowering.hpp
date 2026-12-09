#pragma once

#include "bil/Block.hpp"
#include "bil/Interpreter.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// The generic lowering: bIL into amd64 code, operation by operation, one guest instruction at a time,
// for whatever the block selector does not select. Before and after the
// instruction, the guest's state is where translated code keeps it (see
// translate/amd64/Translator.cpp): the general registers in the host's, ESP in R9, the
// flags in RFLAGS, the x87, MMX and SSE state in the host's. Within it:
//
// - every operation's value is a bil::Cell in the context's LoweredValue, at the operation's index, as the
//   interpreter keeps them, so that operations without code of their own run their interpreter
//   handler through the helper stub;
// - the flags are in the context's FlagsImage, while the instruction's own code computes
//   with the host's;
// - where the instruction reads or writes the x87, MMX, SSE or MXCSR state, all of it is
//   in the context's FloatImage, as FXSAVE writes it, and the x87 is the code's to convert
//   with. Where it reads or writes the x87 or MMX registers or TOP, they are in the
//   context's FPR by their physical numbers, as bIL numbers them, while TOP moves: f80s,
//   as FXSAVE writes them; registers the stack pops are tagged empty, and those written
//   valid.
//
// Both images go back into the host's state where the instruction ends and wherever it
// leaves. An access to guest memory that faults midway leaves the guest's flags and
// floating state in the images rather than in the host's.
namespace bjit::lower::amd64
{
    // What an instruction is lowered into: the translation of its block, which emits the
    // ways out of it, with the guest's state at its homes.
    class Translation
    {
    public:
        virtual ~Translation() = default;

        virtual asmjit::x86::Assembler& assembler() noexcept = 0;
        // Whether guest addresses are based; see ExecutionStubTable.
        virtual bool based() const noexcept = 0;
        // Whether the guest's flags may be read after the instruction.
        virtual bool flagsLiveAfter() const = 0;
        // Data placed after the block's code.
        virtual asmjit::x86::Mem constant(std::span<const std::byte> bytes, std::uint32_t alignment) = 0;

        // Goes on at target, through a jump that may be linked.
        virtual void jump(Address target) = 0;
        // Goes on at taken where condition holds of the guest's flags, at notTaken
        // otherwise, both through jumps that may be linked.
        virtual void branch(asmjit::x86::CondCode condition, Address taken, Address notTaken) = 0;
        // Goes on at zero where ECX, in its home, is zero; otherwise at taken where condition
        // holds of the guest's flags, or where there is none, at notTaken otherwise. Leaves
        // the flags as they are, as JECXZ and LOOP do.
        virtual void branchOnCount(Address zero, std::optional<asmjit::x86::CondCode> condition, Address taken, Address notTaken) = 0;
        // Before a store of size bytes at the guest address that LEA computes from address:
        // the pages it writes; after it, their marks. See amd64/WriteMarks.hpp.
        virtual void preparePages(const asmjit::x86::Mem& address, std::int32_t size) = 0;
        virtual void markPages(std::int32_t size) = 0;
        // Before a repeated string instruction storing elements of size bytes from the guest
        // address in start: where it starts; after it, the marks of the pages from there to
        // end, where it stopped.
        virtual void prepareRange(const asmjit::x86::Gp& start) = 0;
        virtual void markRange(const asmjit::x86::Gp& end, std::int32_t size) = 0;
        // Goes on at target through the dispatcher.
        virtual void exit(Address target) = 0;
        // Goes on at the guest address in R14D.
        virtual void indirect() = 0;
        // Calls target, or the guest address in R14D where there is none, its return
        // address already pushed, and goes on where it returns to next.
        virtual void call(std::optional<Address> target, Address next) = 0;
        // Returns to the guest address in R14D.
        virtual void returnTo() = 0;
        virtual void stop(StopReason reason, Address address) = 0;
    };

    enum class Outcome
    {
        // The block's code goes on with the next instruction.
        Continue,
        EndBlock
    };

    // Whether block, the operations lifted from one guest instruction, can be lowered: it has no
    // more values than the context holds, and the lifter took the instruction.
    bool lowerable(const bil::Block& block) noexcept;

    // Lowers block, the operations lifted from the guest instruction at block.Start, which
    // prepared holds ready to interpret, into translation. next is the address after the
    // instruction; continues, whether the block's code may go on there, where the operations jump.
    // Calls go on after their return.
    Outcome lowerInstruction(Translation& translation, const bil::Block& block, const bil::PreparedBlock& prepared, Address next, bool continues);
}
