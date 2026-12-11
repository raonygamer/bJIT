#pragma once

#include "bil/Interpreter.hpp"
#include "lower/Failure.hpp"
#include "lower/Lowering.hpp"
#include "translate/CodeCache.hpp"

#include <bjit/Memory.hpp>

#include <asmjit/x86.h>

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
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
        // As LeaveStub, with the status flags in the host's, which it stores first; null
        // where the stubs have none.
        void* LeaveStatusStub = nullptr;
        // Where it leaves with the state at its homes, as directly translated code does:
        // from a linked exit's jump, until the dispatcher links it.
        void* ExitStub = nullptr;
        // The exit stub's entry that stores the status flags from the host's first; null
        // where the stubs have none, and the code stores them itself.
        void* ExitStatusStub = nullptr;
        // Where a hooked instruction goes first, as the direct translator's does.
        void* HookStub = nullptr;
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
        // Where the next segment's code follows the block's: the guest address it starts
        // at, which the block's own exit to it, a call returning there or a linked jump
        // there, goes on at by falling into it, see encode.
        std::optional<Address> Continuation;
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
        // Where EncoderEnvironment::Offsets asks for them: where each of the lowerings'
        // instructions starts and ends, in the segments' order, how many bytes of the code
        // kept off the way the block goes on each has, and of the frames' code and the code
        // that leaves as recorded, how many bytes.
        std::vector<std::uint32_t> Offsets;
        std::vector<std::uint32_t> Ends;
        std::vector<std::uint32_t> OffWayBytes;
        std::uint32_t FrameBytes = 0;
        std::uint32_t LeaveBytes = 0;
    };

    // A lowered block of a translation's, and what its code needs of where it runs.
    struct EncodedSegment
    {
        const Lowering* Code = nullptr;
        EncoderEnvironment Environment;
    };

    // Writes the code of a translation's lowered blocks with assembler, from where it is,
    // into out: each block's in order, up to its exit to the next one's where it has one,
    // which falls into that, then what each keeps off that way at the end: the last block's
    // first, right after its own code, then the others' in order. A translation goes on
    // after a call as the direct translator's does: its blocks
    // are those its calls end, each the next one's continuation.
    //
    // The code keeps a frame on the host's stack, made where the block starts: the
    // interpreter's frame, the exit a handler records, and a cell for each spill slot. A
    // block is entered as its caller's call or jump left the stack, on a 16-byte boundary
    // or 8 bytes below one, as the direct translator's code is, and the frame's size is
    // whole cells; making the frame reads its pages, its last byte last (Probes), and
    // leaves the flags, which the block has as it was entered with them. A general
    // register is a cell's Low in its slot, a vector one the whole cell. A call passes its
    // handler the operation and that frame, as the interpreter's loop does, with the stack
    // aligned for it; an exit as recorded has leaveAsRecorded make the record the
    // thread's and goes to the stubs' leave, which drops the frame with the return
    // frames.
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
    // An exit by a call drops the frame, and calls as the direct translator's code does:
    // as the linked exit's jump, linked by the dispatcher, or what the table has for R14.
    // Its return comes back after the call with the guest address in R14D, checked
    // against the address the call returns to (ReturnChecks): on into the next segment's
    // code where it continues there, else to that block by a linked jump; looked up where
    // it is another. An exit by a return drops the frame and returns as the host does.
    // The stubs enter guest code by a call, so that the sentinel's frame is one too.
    //
    // A marker stores its instruction's address in EIP, for a fault in a handler to be
    // told at; a hooked one then goes to the hook stub and a watched one has a patch
    // point, as in the direct translator's code.
    //
    // Encoding's offsets are from origin, the assembler's offset where the block's code
    // starts: before an entry check emitted ahead of the segments, where the code cache
    // counts them from. The assembler's offset as encoding begins, by default.
    std::optional<Failure> encode(asmjit::x86::Assembler& assembler, std::span<const EncodedSegment> segments, Encoding& out, std::optional<std::size_t> origin = std::nullopt);

    // The optimizations a block encoded for based guest addressing, or not, may be lowered
    // with: based, without Addresses, whose folded addresses its base leaves no room for.
    constexpr LoweringOptimizations encodable(LoweringOptimizations optimizations, bool based) noexcept
    {
        return based ? optimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Addresses) & ~static_cast<LoweringOptimizations>(LoweringOptimization::Indexed) & ~static_cast<LoweringOptimizations>(LoweringOptimization::Absolute) : optimizations;
    }
}
