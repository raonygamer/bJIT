#pragma once

#include "bil/Interpreter.hpp"
#include "lower/Failure.hpp"
#include "lower/Lowering.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <cstdint>
#include <expected>
#include <utility>
#include <vector>

namespace bjit::lower::amd64
{
    // What a block's code needs of where it runs: the execution stubs it goes to, and
    // whether guest addressing is based.
    struct EncoderEnvironment
    {
        // Where code leaves for the dispatcher with the guest's state in the context.
        void* LeaveStub = nullptr;
        // Where it leaves with the state at its homes, as directly translated code does:
        // from a linked exit's jump, until the dispatcher links it.
        void* ExitStub = nullptr;
        // The exit stub's entry that stores the status flags from the host's first; null
        // where the stubs have none, and the code stores them itself.
        void* ExitStatusStub = nullptr;
        // Where a hooked instruction goes first, as the direct translator's does.
        void* HookStub = nullptr;
        // What a copy of the x87 stack to the context and from it calls: the stubs'
        // thunks, which keep every register and the flags.
        void* StoreStack = nullptr;
        void* LoadStack = nullptr;
        bool Based = false;
        // Whether the flags whole move to a register and back by LAHF and SAHF, see
        // LoweringOptimization::Status; by PUSHFQ and POPFQ otherwise.
        bool StatusBytes = false;
        // Whether the flags are dead where a call's return goes on, so that the return's
        // check may change them, see ExitCode::Call.
        bool ReturnFlagsDead = false;
        // Whether a block that puts nothing in a frame makes none, see
        // LoweringOptimization::Frames.
        bool Frames = false;
        // Whether an entry computed with the top, the top dropped right after, is the
        // x87's popping form, see LoweringOptimization::Popped.
        bool Popped = false;
        // Where the offsets of the block's instructions are asked for, as Encoding has them.
        bool Offsets = false;
    };

    // What the encoder tells of the code it wrote. Offsets are from where the code starts.
    struct Encoding
    {
        // Each guest instruction's code, and its address.
        std::vector<std::pair<std::uint32_t, Address>> Instructions;
        // Each watched instruction's patch point, and its address.
        std::vector<std::pair<std::uint32_t, Address>> PatchPoints;
        // The operations the code's calls give their handlers, which the code points at:
        // they stay where they are for as long as the code may run.
        std::vector<bil::Instruction> Operations;
        // Each instruction that accesses the guest's memory, and its landing, in order.
        std::vector<GuardedAccess> Accesses;
        // Each check of where a call's return comes back, see ExitCode::Call.
        std::vector<ReturnCheck> ReturnChecks;
        // Each read of the host's stack below where the code goes on, in order.
        std::vector<StackProbe> Probes;
        // Where EncoderEnvironment::Offsets asks for them: where each of the lowering's
        // instructions starts, and after them where the code after the last does, and its
        // end. An instruction encoded with the one before it starts where that one ends.
        std::vector<std::uint32_t> Offsets;
    };

    // Writes a lowered block's code with assembler, from where it is.
    //
    // The code keeps a frame on the host's stack, made where the block starts: the
    // interpreter's frame, the exit a handler records, and a cell for each spill slot. A
    // block is entered as a function is after its call, the stack 8 bytes below a 16-byte
    // boundary (see ExecutionStubTable), and the frame's size leaves it on one; making the
    // frame leaves the flags, which the block has as it was entered with them. A general
    // register is a cell's Low in its slot, a vector one the whole cell. A call passes its
    // handler the operation and that frame, as the interpreter's loop does; an exit as
    // recorded has leaveAsRecorded make the record the thread's and goes to the stubs'
    // leave, which drops the frame with the return frames.
    //
    // An instruction of the host's is the one Instruction.hpp names, on its operands as
    // Width and the host description's widths size them. The guest's memory is at its
    // address, a register's 64 bits, from the guest's base where addressing is based. One
    // that accesses it is told in Accesses with its landing, where the fault handler
    // resumes the thread when the access faults, the stop the thread's by then; an exit
    // with the stop the thread's goes to the stubs' leave as it is.
    //
    // A linked exit drops the frame and has the jump BlockLinker links, which leads to
    // code that leaves by the exit stub, with where the jump is for the dispatcher, until
    // then. The homes are loaded by then, the flags too, which dropping the frame leaves.
    // An exit to a computed address drops the frame the same way and looks the address
    // up, in R14, in the context's table of indirect entries, as the direct translator's
    // code does.
    //
    // An exit by a call drops the frame and 8 bytes more, so that the callee is entered as
    // every block is, reads the host's stack a page below (Probes), and calls: as the
    // linked exit's jump, linked by the dispatcher, or what the table has for R14. Its
    // return comes back after the call with the guest address in R14D, checked against
    // the address the call returns to (ReturnChecks): on to that block by a linked jump,
    // else looked up. An exit by a return drops the frame and returns as the host does.
    // The stubs enter guest code by a call, so that the sentinel's frame is one too.
    //
    // A marker stores its instruction's address in EIP, for a fault in a handler to be
    // told at; a hooked one then goes to the hook stub and a watched one has a patch
    // point, as in the direct translator's code.
    std::expected<Encoding, Failure> encode(asmjit::x86::Assembler& assembler, const Lowering& lowering, const EncoderEnvironment& environment);

    // The optimizations a block encoded for based guest addressing, or not, may be lowered
    // with: based, without Addresses, whose folded addresses its base leaves no room for.
    constexpr LoweringOptimizations encodable(LoweringOptimizations optimizations, bool based) noexcept
    {
        return based ? optimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Addresses) & ~static_cast<LoweringOptimizations>(LoweringOptimization::Indexed) & ~static_cast<LoweringOptimizations>(LoweringOptimization::Absolute) : optimizations;
    }
}
