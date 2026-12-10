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
    // A marker stores its instruction's address in EIP, for a fault in a handler to be
    // told at; a hooked one then goes to the hook stub and a watched one has a patch
    // point, as in the direct translator's code.
    std::expected<Encoding, Failure> encode(asmjit::x86::Assembler& assembler, const Lowering& lowering, const EncoderEnvironment& environment);
}
