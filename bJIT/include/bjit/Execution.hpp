#pragma once

#include <bjit/Export.hpp>
#include <bjit/Memory.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace bjit
{
    // Identifies a guest thread for as long as bJIT runs it. IDs are not reused.
    using ThreadID = std::uint32_t;

    // Returning to this address ends the thread. It lies in the Xbox flash ROM window,
    // which guests never execute, so a start routine may be given it as its return address.
    constexpr Address ThreadExitAddress = 0xFFFFFFF0;

    // The rate of the guest's time-stamp counter, which RDTSC reads: the Xbox CPU's
    // 733.33 MHz clock, kept from the host's steady clock whatever the host CPU runs at.
    constexpr std::uint64_t TimeStampFrequency = 733'333'333;

    enum class StopReason : std::uint32_t
    {
        None,
        // Guest code raised an exception, as the CPU would; FaultKind says which.
        Fault,
        // The instruction at EIP has no translation yet.
        UnsupportedInstruction,
        UndecodableInstruction,
        // Control reached a kernel export that nothing is bound to.
        KernelCall,
        // Control reached an address outside the guest's loaded code.
        InvalidTarget,
        // The thread returned to ThreadExitAddress, or a host function ended it.
        ThreadExit,
        // The thread ended because a stop was requested.
        Terminated
    };

    enum class FaultKind : std::uint32_t
    {
        AccessViolation,
        IllegalInstruction,
        Arithmetic
    };

    // How guest code runs. Translated: as host code, block by block. Lowered: as host code
    // lowered from each block's bIL, see docs/lowering.md, on the hosts that have a
    // lowering, amd64 only; elsewhere a guest set to run in it does not run, and its run
    // fails with ErrorCode::Unsupported. A block the lowering fails on fails the run too.
    // Interpreted: lifted to bIL and interpreted block by block, many times slower, for
    // checking the lifter against whole games. Interpreted code is no translation: watched
    // instructions get no patch points, and translation rules are not asked.
    enum class ExecutionMode
    {
        Translated,
        Lowered,
        Interpreted
    };

    // Chooses how guest code runs, for the whole process: a Recompiler takes it when its
    // guest first runs.
    BJIT_API void setExecutionMode(ExecutionMode mode) noexcept;
    BJIT_API ExecutionMode executionMode() noexcept;

    // What the blocks the execution mode runs are checked against as the guest runs them.
    // Interpreted, for Lowered only: before a block that the dispatcher enters, the
    // interpreter runs it on a copy of the thread's state, and its stores to guest memory
    // are undone; after the block, where the thread goes on where the interpreter's would,
    // each slot of guest state and each byte the interpreter stored that differs is logged
    // (LogCategory::Coherence) and made the interpreter's, so that the guest runs on as the
    // interpreter would have it. A block is checked its first runs, unlinked, and then
    // linked and run on unchecked. Slow, and other threads may see the interpreter's stores
    // before they are undone: for finding where the lowering differs.
    enum class CoherenceReference
    {
        None,
        Interpreted
    };

    // Chooses the reference, for the whole process: a Recompiler takes it when its guest
    // first runs.
    BJIT_API void setCoherenceReference(CoherenceReference reference) noexcept;
    BJIT_API CoherenceReference coherenceReference() noexcept;

    // How many checked runs of blocks, in the whole process, left state or memory that
    // differed from the reference's: but those of blocks whose code computes with an
    // instruction of the host's whose result is the vendor's in its last bits, as an
    // estimate's is, which coherenceVendorDifferences counts. Both are logged.
    BJIT_API std::uint64_t coherenceDifferences() noexcept;
    BJIT_API std::uint64_t coherenceVendorDifferences() noexcept;

    // How many runs of blocks, in the whole process, were checked against the reference:
    // none where nothing was checked, which no difference then tells of.
    BJIT_API std::uint64_t coherenceChecks() noexcept;

    // Where blocks whose checked runs differ from the reference's are captured, for the
    // lowering's tests to run again: a file for each block, its first run that differs, of
    // its bIL, the guest state it was entered with and the guest memory the reference read or
    // stored, as it was then. They hold the guest's code and data. Empty, as it starts:
    // nowhere. For the whole process: a Recompiler takes it when its guest first runs.
    BJIT_API void setCoherenceCapture(std::filesystem::path folder);
    BJIT_API std::filesystem::path coherenceCapture();

    // What the blocks the execution mode translates are compared with as they are
    // translated, for finding where their code is worse. Direct, for Lowered only: each
    // block lowered is translated directly too, that code discarded, and where the two
    // differ it is logged (LogCategory::Comparison): a "warning: " where the lowered code
    // covers other guest instructions or is larger, and a "notice: " where it is smaller,
    // which is no proof of anything but most often only tighter code. Translation is about
    // twice as slow; the blocks run as they would.
    enum class BlockComparison
    {
        None,
        Direct
    };

    // Chooses the comparison, for the whole process: a Recompiler takes it when its guest
    // first runs.
    BJIT_API void setBlockComparison(BlockComparison comparison) noexcept;
    BJIT_API BlockComparison blockComparison() noexcept;

    // What the lowering does beyond what a block needs to run right, each a bit of a
    // LoweringOptimizations mask. Without one, lowered code is as right and slower: each
    // has under it what runs without it, for telling which of them a difference comes
    // from.
    enum class LoweringOptimization : std::uint64_t
    {
        // The host's own instructions for the bIL operations it has forms of. Without it,
        // every operation is a call of its interpreter handler.
        Forms = std::uint64_t{ 1 } << 0,
        // A condition read from the host's flags where they still hold it. Without it,
        // every condition is made a value in a register, and read from that.
        Flags = std::uint64_t{ 1 } << 1,
        // A value its form leaves in the host's flags made in a register only where
        // something reads it from one. Without it, every such value has its register.
        Demand = std::uint64_t{ 1 } << 2,
        // Instructions reordered where what orders them allows: what leaves a condition
        // in the host's flags right before what reads it, and a block's status flags
        // computed, in bIL, right before what reads them or may see them. Without it,
        // they stay in bIL's order.
        Schedule = std::uint64_t{ 1 } << 3,
        // The guest's general registers kept in the host's that are their homes through a
        // block, and stored to the context only where something reads them there.
        // Without it, each is in the context between a block's edges.
        Homes = std::uint64_t{ 1 } << 4,
        // A block's values kept in the host's registers from one instruction to the
        // next, and stored to the frame only where a register is needed for another or
        // the block's ways meet. Without it, each is in the frame between instructions.
        Registers = std::uint64_t{ 1 } << 5,
        // Guest state brought between the host's registers and the context only where
        // something needs it on the other side, and the host's control values loaded
        // only for a call that computes by them. Without it, every part is brought to
        // where the block has it as soon as it is elsewhere.
        Transitions = std::uint64_t{ 1 } << 6,
        // The bits of one byte of guest state that a block writes with nothing between
        // that may see them, the flags above all, written at once. Without it, each bit
        // is written where its operation is.
        Writes = std::uint64_t{ 1 } << 7,
        // A value that ends in a guest register computed in the host's register that is
        // its home, where the home holds nothing needed meanwhile. Without it, every
        // value is computed in a temporary and copied to the home.
        Targets = std::uint64_t{ 1 } << 8,
        // A block's value kept across a call of the host's functions in a register the
        // host's convention keeps. Without it, every value is in the frame across a call.
        Kept = std::uint64_t{ 1 } << 9,
        // A constant taken as the immediate of the instruction that reads it, where the
        // host's instruction holds one. Without it, every constant is loaded into a
        // register and read from there.
        Immediates = std::uint64_t{ 1 } << 10,
        // A carry, an overflow or a comparison with zero read from the flags of the
        // instruction that computed the value it is of. Without it, each is computed by
        // instructions of its own.
        Fused = std::uint64_t{ 1 } << 11,
        // The guest's status flags moved from the host's flags to a register and back
        // by LAHF and SAHF, with SETO and an addition for the overflow flag, where the
        // flags must be kept whole: a fraction of PUSHFQ's and POPFQ's time. Without
        // it, by PUSHFQ and POPFQ.
        Status = std::uint64_t{ 1 } << 12,
        // A guest call a call of the host's, and its return the host's return, which
        // the processor predicts: the return comes back to the code after the call,
        // where the translation goes on as the direct translator's does, the bIL block
        // after the call lowered too, its code right there. Without it, a call is a
        // linked jump, and a return finds its block as any computed address's is found.
        Calls = std::uint64_t{ 1 } << 13,
        // A fault stops its thread with the guest's state as it is found: where the
        // status flags the context has are stale there, they become the host's flags as
        // the access found them, so no access needs the guest's own standing, nor the
        // block to keep those it was entered with for its accesses; and the guest's
        // registers are what their homes hold, so a value may be in a home before an
        // access the guest's instruction order has it written after, as the direct
        // translator's PUSH writes ESP before its store, and a home whose guest value is
        // dead may hold another the block computes (Borrowed). Without it, an access has the
        // status standing in the host's flags, restored where needed, and every home the
        // guest's value there.
        Found = std::uint64_t{ 1 } << 14,
        // An access's address, a register plus constants or a register shifted left by
        // 1 to 3 bits plus constants, folded into its addressing, which wraps at 4 GB as
        // the guest's: one instruction. Not with based guest addressing, whose base is
        // the address's 64-bit part. Without it, the address is computed first.
        Addresses = std::uint64_t{ 1 } << 15,
        // Write marks as the direct translator makes them: none for stores through the
        // guest's stack pointer, as the stack is not tracked; stores at constants from
        // one value within a page marked once, after the last of them; and the map's
        // address, whose low half is the page shift, kept in the register the direct
        // translator keeps it in, or where the host keeps none, loaded once in a block.
        // Without it, every store marks, loading both.
        Marks = std::uint64_t{ 1 } << 16,
        // Of Addresses: an addition of two values under the constants, one of them
        // shifted left by 1 to 3 bits or neither, folded too, [ebx+ecx*4+8] one memory
        // operand. Without it, the addition is computed first.
        Indexed = std::uint64_t{ 1 } << 17,
        // Of Addresses: a constant address below 2 GB, with the constants added to it,
        // the access's memory operand alone, no register holding it. Without it, the
        // address is a register's.
        Absolute = std::uint64_t{ 1 } << 18,
        // A frame on the host's stack only for a block that puts something in it: spill
        // slots, calls of handlers, exits as recorded; a value moved between the x87 and
        // another register goes through the thread's context. Without it, every block
        // makes one, and such a value goes through a slot of it.
        Frames = std::uint64_t{ 1 } << 19,
        // An x87 entry computed with the top, the top dropped right after, the x87's
        // popping form: fmulp st(i), st0. Without it, the computation and fstp st0.
        Popped = std::uint64_t{ 1 } << 20,
        // A fault's landing where guest state is at the access as at a linked exit: no
        // code of the block's, the fault handler having the thread go on at the stubs'
        // exit, which stores it, as a directly translated block's fault does. Without
        // it, each such landing is the block's own code that stores it.
        Landings = std::uint64_t{ 1 } << 21,
        // A value in a home rather than a temporary, where the home's guest value is
        // needed by nothing over the value's life, nothing else names the home then, and
        // no value made then ends in it: the direct translator's scratch registers are
        // so the guest's own, whose instructions the host encodes shorter. Without it,
        // a value is in a home only where it ends there.
        Borrowed = std::uint64_t{ 1 } << 22,
        // The guest's status flags left unspecified where a block leaves for code that
        // writes them all before it reads one, as the direct translator decides it there:
        // what computes them only for that way out is not translated, and the way out
        // keeps none. Each such block is invalidated with the code it was decided by.
        // Without it, every way out keeps the flags the block left.
        ExitFlags = std::uint64_t{ 1 } << 23,
        // A spilled value that one instruction made of a constant alone made again where
        // it is read, rather than stored and loaded: the constant is no slot's. Without
        // it, every spilled value is stored.
        Remade = std::uint64_t{ 1 } << 24,
        // A copy between general registers of a value of 32 bits or fewer of those bits
        // alone, which the host encodes shorter, as the direct translator does: the
        // rest is zero either way. Without it, a copy is of the register whole.
        Narrowed = std::uint64_t{ 1 } << 25,
        // Of Addresses: a store of an addition, a subtraction or a logical operation of
        // a load from the same address, all three of one guest instruction, which
        // nothing else reads, an instruction on the memory itself, as the guest's
        // DEC [EBP+0x10] is. Without it, the load, the operation and the store are each
        // their own.
        Updates = std::uint64_t{ 1 } << 26,
        // Of Addresses: a load that an insert of it into a register's low bits takes as its
        // memory operand, as the guest's MOV CL, [EBP-0x19] is, where others read it too:
        // each reads the insert's low bits in its place, where its form reads only those.
        // Without it, such a load is its own, in a register of its own.
        Merged = std::uint64_t{ 1 } << 27,
        // Of Immediates: a store of a constant another form has made a register of is of
        // that register, as the guest's MOV [EAX+0x08], EDX is, which mov to memory holds
        // in no bytes, and an immediate in as many as it stores. Without it, such a
        // constant is the store's immediate.
        Reused = std::uint64_t{ 1 } << 28,
        // Of Forms: a form that reads, in place of its operands, values they are computed
        // from, as BTR, BTS and BTC read the number of the bit a shift of one clears, sets
        // or flips, and ucomisd the two floats whose comparisons the guest's flags are made
        // of, Form::ReadsInstead; what computes the operands, then read by none, is
        // folded. Without it, no such form is chosen.
        Through = std::uint64_t{ 1 } << 29,
        // A translation assumes the x87 stack's top and tags the thread has where it is
        // translated, where its first bIL block reads them as it is entered, and checks
        // them there: its pushes and pops are of fixed registers, and it stores the top and
        // tags it leaves as constants. Where they differ, the address is translated again
        // assuming nothing, for good. See docs/x87.md. Without it, the code computes them
        // as it runs.
        Shape = std::uint64_t{ 1 } << 30,
        // Of Demand: the additions after a copy or a fill that advance its addresses past
        // it, as the guest's REP MOVS sets ESI and EDI, the registers the host's own
        // instruction leaves so, with no instruction of their own. Without it, each
        // addition is computed.
        Advanced = std::uint64_t{ 1 } << 31,
        // Of Demand: a division of a dividend twice its divisor's width, as the guest's
        // DIV and IDIV are lifted, that the host's own division of that width makes, its
        // fault the guest's: the remainder of the same operands and the check that the
        // quotient fits are folded into it, one division. Without it, the remainder
        // divides again and the check is computed.
        Divided = std::uint64_t{ 1 } << 32,
        // Of Demand: a flags value with two or more of its bits packed, by a tree of ors
        // that gathers them or by stores of i1 state, read whole once where it is made,
        // its image, and those bits packed from it, masked and shifted once. Without it,
        // each bit is its own instruction's, and each is shifted into place.
        Imaged = std::uint64_t{ 1 } << 33,
        // The guest's status flags, stale in the context where the block leaves through
        // the dispatcher (a fault's landing, an exit the dispatcher takes, a stop), left
        // in the host's for the stubs' leave, which stores them: one instruction, the
        // jump. Without it, the block stores them itself before it jumps there.
        LeftStatus = std::uint64_t{ 1 } << 34,
        // The host's control values, MXCSR's and the x87's control word, where the block
        // leaves through the dispatcher without a call first (a fault's landing, an exit
        // the dispatcher takes, a stop), loaded by the stubs' leave, which loads them
        // anyway. Without it, the block loads them before it jumps there.
        LeftControls = std::uint64_t{ 1 } << 35,
        // A fault's landing whose moves of guest state are another's and more, where the
        // two leave alike, makes only the more and goes on into the other, the one of the
        // most moves it can: a chain of landings, each the code the one before it lacks.
        // Without it, each landing makes all of its own.
        Chained = std::uint64_t{ 1 } << 36,
    };

    using LoweringOptimizations = std::uint64_t;

    inline constexpr LoweringOptimizations AllLoweringOptimizations = (std::uint64_t{ 1 } << 37) - 1;

    // The ones chosen as the process starts.
    inline constexpr LoweringOptimizations DefaultLoweringOptimizations = AllLoweringOptimizations;

    // The name an optimization is chosen by, its own in lower case; and the one of that
    // name, or zero where there is none.
    BJIT_API std::string_view loweringOptimizationName(LoweringOptimization optimization) noexcept;
    BJIT_API LoweringOptimizations loweringOptimizationNamed(std::string_view name) noexcept;

    // Chooses the optimizations, for the whole process: a Recompiler takes them when its
    // guest first runs. DefaultLoweringOptimizations, as it starts.
    BJIT_API void setLoweringOptimizations(LoweringOptimizations optimizations) noexcept;
    BJIT_API LoweringOptimizations loweringOptimizations() noexcept;

    // Which bIL operations the lowering expands into simpler ones before it covers a block,
    // docs/semantics.md section 7. A setting, not an optimization: what runs is as right
    // either way.
    enum class LoweringExpansion : std::uint8_t
    {
        // Those the host's legality table expands, for want of a form.
        Legal,
        // Every operation an expansion exists for, legal or not: for testing the
        // expansions on a host that needs none of them.
        All
    };

    // Chooses the expansion, for the whole process, as setLoweringOptimizations does the
    // optimizations. LoweringExpansion::Legal, as it starts.
    BJIT_API void setLoweringExpansion(LoweringExpansion expansion) noexcept;
    BJIT_API LoweringExpansion loweringExpansion() noexcept;

    // Where the lowering's verifier checks a block. A setting, not an optimization: a block
    // that breaks a rule is refused either way, and translated directly.
    enum class LoweringCheck : std::uint8_t
    {
        // The block the last stage leaves: what the title runs.
        Result,
        // The block each stage leaves, so that a failure names the stage that broke the
        // rule: for the census and the tests, at about a fifth more translation time.
        EveryStage
    };

    // Chooses the check, for the whole process, as setLoweringOptimizations does the
    // optimizations. LoweringCheck::Result, as it starts.
    BJIT_API void setLoweringCheck(LoweringCheck check) noexcept;
    BJIT_API LoweringCheck loweringCheck() noexcept;

    // The guest's registers at the point execution stopped.
    struct RegisterState
    {
        std::uint32_t EAX;
        std::uint32_t ECX;
        std::uint32_t EDX;
        std::uint32_t EBX;
        std::uint32_t ESP;
        std::uint32_t EBP;
        std::uint32_t ESI;
        std::uint32_t EDI;
        Address EIP;
        std::uint32_t EFLAGS;
    };

    struct StopInfo
    {
        StopReason Reason;
        ThreadID Thread;
        RegisterState Registers;
        FaultKind Fault;
        // The address an access violation touched.
        Address FaultAddress;
        std::uint32_t KernelOrdinal;
        // The instruction at EIP, disassembled, when it is readable.
        std::string Instruction;
    };

    // Where a new guest thread starts. The caller owns the stack and the memory FS points
    // at, and lays out whatever the start routine expects on its stack, including the
    // return address.
    struct ThreadStart
    {
        Address EntryPoint;
        Address StackPointer;
        // The thread's FS base, at which guests expect the kernel's KPCR.
        Address FSBase;
    };

    // Notifications from running guest threads. Each is called on the thread it concerns,
    // or on the thread that requested the stop, and must not block on other guest threads.
    struct ExecutionCallbacks
    {
        // A stop was requested, by the host or because a thread stopped abnormally. Host
        // functions that block, such as kernel waits, must return when this is called.
        std::function<void()> StopRequested;
        // A thread ended, for any reason.
        std::function<void(const StopInfo&)> ThreadStopped;
        // A host thread that is no guest thread calls guest code for the first time, with the
        // guest thread ID it is given: lays out its stack and FS base as for a thread that is
        // started, without a start routine. Without it, bJIT lays out a standalone stack and
        // control region.
        std::function<Result<ThreadStart>(ThreadID)> ThreadAttached;
        // The attached thread exited, or the Recompiler is destroyed.
        std::function<void(ThreadID)> ThreadDetached;
    };
}
