#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <vector>

namespace bjit::benchmarks
{
    /// The benchmark's guest code, generated for i386 at BenchmarkImage::TextAddress. Each
    /// entry is cdecl, takes a count at [esp+4] and returns a checksum in EAX.
    ///
    /// Micro kernels, which read only the lower half of the working area, zero. Of a count n,
    /// each does n iterations of one pattern.
    ///
    /// Kernels calling a small function of their own n times: plain, as a host binding, as a
    /// host binding that keeps none of BindingTraits, hooked with hookFunction, hooked with
    /// hookReturn; and a loop of n iterations whose instruction at HookedInstruction is
    /// hooked with hookInstruction. The caller binds and hooks the targets.
    ///
    /// The macro program: n passes over every root function, which call into the middle and
    /// leaf tiers, directly and through tables; working on the upper half of the working
    /// area.
    struct Program
    {
        std::vector<std::uint8_t> Code; ///< The code, to load at BenchmarkImage::TextAddress.

        guest::Address ALU = 0;              ///< A micro kernel: a dependent multiply, add, shift and xor chain.
        guest::Address MemorySequential = 0; ///< A micro kernel: a dword load a step, through 4 MB.
        guest::Address Globals = 0;          ///< Three nearby absolute loads.
        guest::Address MemoryCounter = 0;    ///< Decrement a counter through a pointer and branch on zero.
        guest::Address ShortCounter = 0;     ///< A 16-bit reference count with a zero check.
        guest::Address ByteCounter = 0;      ///< Increment a low byte and read its overflow.
        guest::Address EqualBytes = 0;       ///< REPE through the entire nine-byte key.
        guest::Address DifferentBytes = 0;   ///< REPE with a mismatch on the first byte.
        guest::Address ByteCompare = 0;      ///< Compare byte fields and read both low-nibble borrows.
        guest::Address ClearSelect = 0;      ///< Materialize Boolean values from register comparisons.
        guest::Address ShuffleAxes = 0;      ///< Rotate two XYZ vectors in opposite directions.
        guest::Address JoinSelect = 0;       ///< Select a new accumulator across two short forward branches.
        guest::Address GuardLoad = 0;        ///< Read a field only when its condition holds.
        guest::Address GuardStore = 0;       ///< Update a floating upper bound with a guarded store.
        guest::Address UnsignedFloat = 0;    ///< Convert unsigned words with a conditional floating addition.
        guest::Address FieldChain = 0;       ///< Follow a ring of four linked records through short field offsets.
        guest::Address TruncateCall = 0;     ///< Call a floating point conversion helper.
        guest::Address TruncateTarget = 0;   ///< Conversion helper replaced by an ARM64 rule.
        guest::Address ConditionalSum = 0;   ///< Conditionally add an offset and increment a counter.
        guest::Address GetterCall = 0;       ///< Call a leaf that returns its first argument.
        guest::Address SignGuard = 0;        ///< Branch on the sign of a tested word.
        guest::Address GuardedGlobals = 0;   ///< Read globals across a guard and several guest pages.
        guest::Address GlobalCounter = 0;    ///< Increment and reload a 16-bit global.
        guest::Address FieldOffsets = 0;     ///< A chain of LEAs with large signed displacements.
        guest::Address TableOffsets = 0;     ///< Indexed loads from a constant table.
        guest::Address TableAddress = 0;     ///< Read an indexed field and calculate its address.
        guest::Address MemoryRandom = 0;     ///< A micro kernel: a dword load at a random place in 16 MB.
        guest::Address Branches = 0;         ///< A micro kernel: a branch on a random bit.
        guest::Address IntegerGuards = 0;    ///< Zero and sentinel checks with a common exit.
        guest::Address ShiftFlags = 0;       ///< Read both carry and overflow from an immediate shift.
        guest::Address ShiftCarry = 0;       ///< Variable shift with a carry consumer.
        guest::Address BitMask = 0;          ///< A variable bit mask and bit reader.
        guest::Address ByteBounds = 0;       ///< Signed and unsigned byte comparisons.
        guest::Address StackPairs = 0;       ///< Four register pushes and pops with a stack read.
        guest::Address ByteMasks = 0;        ///< Complement and mask packed fields.
        guest::Address ByteFlags = 0;        ///< Byte masks and signed tests with partial writes.
        guest::Address Cases = 0;            ///< Consecutive SUB and DEC case tests.
        guest::Address Positive = 0;         ///< Signed and carry-free TEST guards.
        guest::Address RangeGuards = 0;      ///< Signed and unsigned bounds checks.
        guest::Address Scheduled = 0;        ///< Guards with register moves before the branch.
        guest::Address MemoryLimit = 0;      ///< Count against a word limit in memory.
        guest::Address ScheduledRange = 0;   ///< Carry a comparison across writes to its inputs.
        guest::Address ScheduledSelect = 0;  ///< Conditional moves and byte results after an intervening write.
        guest::Address CountSelect = 0;      ///< Track the largest value with a conditional move.
        guest::Address CountScalar = 0;      ///< Stop summing scalar floats at the requested limit.
        guest::Address CountSearch = 0;      ///< Count to a matching index or the end of a range.
        guest::Address IndexedLoop = 0;      ///< Sum a fixed table with a scaled index.
        guest::Address CountUp = 0;          ///< A signed compare and branch over 32 additions.
        guest::Address ScheduledLoop = 0;    ///< Counter with a store before the branch.
        guest::Address ShortCopy = 0;        ///< Copy a short zero-terminated string.
        guest::Address LongCopy = 0;         ///< Copy a longer zero-terminated string.
        guest::Address ShortScan = 0;        ///< Short zero-terminated string from the image.
        guest::Address LongScan = 0;         ///< Multiple vectors of nonzero bytes.
        guest::Address ByteScan = 0;         ///< Read bytes through a zero terminator.
        guest::Address Divide = 0;           ///< Unsigned quotient and remainder.
        guest::Address SignedDivide = 0;     ///< Signed quotient and remainder.
        guest::Address CopyArithmetic = 0;   ///< Copies feeding a product, increment and negation.
        guest::Address WideMultiply = 0;     ///< Both halves of a dword product.
        guest::Address LiveCompare = 0;      ///< Compare used again after a conditional jump.
        guest::Address Select = 0;           ///< Clamp against a stack limit and count values below it.
        guest::Address ByteSelect = 0;       ///< A byte minimum and an unsigned comparison.
        guest::Address Mask = 0;             ///< Select an integer with a carry mask.
        guest::Address StackCleanup = 0;     ///< Restore ESP and expose arithmetic flags at a call.
        guest::Address FrameReturn = 0;      ///< Restore EBP and return while releasing an argument.
        guest::Address PairReturn = 0;       ///< Restore two registers and return.
        guest::Address CallDirect = 0;       ///< A micro kernel: a call to a small function and its return.
        guest::Address CallSeries = 0;       ///< Three small calls with argument setup between them.
        guest::Address CallArguments = 0;    ///< Two calls with caller cleanup between them.
        guest::Address CallGuard = 0;        ///< A zero return skips the second call.
        guest::Address CallIndirect = 0;     ///< A micro kernel: a call through a table of 16 small functions.
        guest::Address StringFill44 = 0;     ///< Fill 11 dwords with REP STOSD.
        guest::Address StringFill64 = 0;     ///< Fill 16 dwords with REP STOSD.
        guest::Address StringFill256 = 0;    ///< Fill 64 dwords with REP STOSD.
        guest::Address StringCopy28 = 0;     ///< A micro kernel: rep movsd of 28 bytes.
        guest::Address StringCopy32 = 0;     ///< A micro kernel: rep movsd of 32 bytes.
        guest::Address StringCopy64 = 0;     ///< A micro kernel: rep movsd of 64 bytes.
        guest::Address StringCopy124 = 0;    ///< A copy ending with three dwords.
        guest::Address StringCopy272 = 0;    ///< A copy that regularly crosses a page.
        guest::Address StringCopy = 0;       ///< A micro kernel: rep movsd of 64 dwords, within 4 MB.
        guest::Address FieldStores = 0;      ///< Store three fields through a shared base and reload the middle one.
        guest::Address AlignedStore = 0;     ///< A tracked MOVAPS store.
        guest::Address UnalignedStore = 0;   ///< A tracked MOVUPS store at the same address.
        guest::Address MixedLanes = 0;       ///< Rebuild a vector after one scalar overwrite.
        guest::Address StoredLanes = 0;      ///< Rebuild a vector from four scalar stores.
        guest::Address VectorRoot = 0;       ///< Reload an aligned vector after updating its low lane.
        guest::Address StackReload = 0;      ///< A round trip through an aligned stack slot.
        guest::Address SSE = 0;              ///< A micro kernel: scalar single-precision multiply and add.
        guest::Address SignMask = 0;         ///< Extract four packed float sign bits.
        guest::Address ByteSignMask = 0;     ///< Extract sixteen byte sign bits.
        guest::Address LargePush = 0;        ///< Pass large immediates through the guest stack.
        guest::Address LargeMove = 0;        ///< Consume full-width integer constants.
        guest::Address ExtractField = 0;     ///< Extract a packed byte after a shift.
        guest::Address PositionField = 0;    ///< Move a masked nibble into place.
        guest::Address ShiftAdd = 0;         ///< Scale an index and add a base.
        guest::Address SignedField = 0;      ///< Sign-extend the low 17 bits using two shifts.
        guest::Address ClearMask = 0;        ///< Clear selected bits of the loop count.
        guest::Address NegateMask = 0;       ///< Form an alignment mask by decrementing and complementing.
        guest::Address ShiftLogic = 0;       ///< Mix a shifted value with another register.
        guest::Address FieldTest = 0;        ///< Branch on a byte loaded into a partial register.
        guest::Address FloatFlags = 0;       ///< Read carry, parity and equality from an SSE comparison.
        guest::Address FloatStatus = 0;      ///< Compare and read the x87 status bits.
        guest::Address PackedSelect = 0;     ///< Select signed words with an MMX comparison mask.
        guest::Address MoveDword = 0;        ///< Load and store a dword through MMX.
        guest::Address MoveHalf = 0;         ///< Store the upper XMM half and reload the lower.
        guest::Address Nibbles = 0;          ///< Exchange nibbles with two byte shifts.
        guest::Address ByteIndex = 0;        ///< Scale a byte by a register count.
        guest::Address CarryChain = 0;       ///< Carry from a low word to a high word.
        guest::Address BorrowSign = 0;       ///< Convert a borrow to a signed step.
        guest::Address ScalarBits = 0;       ///< Pass a stored scalar through a general register.
        guest::Address ScalarSum = 0;        ///< Consume a scalar spill in arithmetic.
        guest::Address ScalarSpill = 0;      ///< Load a stack argument from a general register into XMM.
        guest::Address ScalarStores = 0;     ///< Adjacent scalar arguments on the stack.
        guest::Address Clamp = 0;            ///< Scalar stack value and two bounds.
        guest::Address ScalarChain = 0;      ///< Scalar arithmetic starting with cleared upper lanes.
        guest::Address StackBroadcast = 0;   ///< Scalar stack temporary reloaded through a pointer.
        guest::Address LoadBroadcast = 0;    ///< Scalar argument replicated to four lanes.
        guest::Address ShufflePair = 0;      ///< Merge two high halves and rotate across a scalar store.
        guest::Address LengthSquared = 0;    ///< Three squares summed with SSE1 shuffles.
        guest::Address StatusZero = 0;       ///< Test C0 and C3 after an x87 comparison.
        guest::Address StatusParity = 0;     ///< Use an x87 comparison mask for a parity branch.
        guest::Address PopParity = 0;        ///< LAHF after a floating compare and pop.
        guest::Address PopBranch = 0;        ///< Branch on a floating comparison across FSTP.
        guest::Address FloatParity = 0;      ///< Floating equality through LAHF and TEST AH.
        guest::Address ScheduledBounds = 0;  ///< SSE comparisons separated from jumps by moves.
        guest::Address Bounds = 0;           ///< Six early exits testing three scalar coordinates.
        guest::Address AbsoluteBound = 0;    ///< Compare an x87 magnitude against a scalar bound.
        guest::Address StackReturn = 0;      ///< Transfer a scalar directly through ESP.
        guest::Address FloatCall = 0;        ///< Consume a callee's ST(0) return in SSE.
        guest::Address ScalarReturn = 0;     ///< Round-trip an SSE scalar through a float return slot.
        guest::Address IntegerSpill = 0;     ///< Signed register converted through a stack slot.
        guest::Address IntegerChain = 0;     ///< Serialized conversions with a dependency through EBX.
        guest::Address Precision = 0;        ///< Chained x87 arithmetic with a 24-bit significand.
        guest::Address X87 = 0;              ///< A micro kernel: fild, fmul, fistp through the stack.

        guest::Address CallPlain = 0;         ///< A kernel calling its function plainly.
        guest::Address CallBound = 0;         ///< A kernel calling BoundTarget.
        guest::Address BoundTarget = 0;       ///< The function to bind to the host.
        guest::Address CallBoundLean = 0;     ///< A kernel calling LeanBoundTarget.
        guest::Address LeanBoundTarget = 0;   ///< The function to bind to the host keeping none of BindingTraits.
        guest::Address CallNested = 0;        ///< A kernel whose host binding calls back into the guest.
        guest::Address NestedTarget = 0;      ///< The binding that calls the guest without arguments.
        guest::Address CallNestedStack = 0;   ///< As CallNested, with two stack arguments.
        guest::Address NestedStackTarget = 0; ///< The binding that passes the arguments.
        guest::Address Increment = 0;         ///< The guest increment used by the plain and nested calls.
        guest::Address CallHooked = 0;        ///< A kernel calling HookedTarget.
        guest::Address HookedTarget = 0;      ///< The function to hook with hookFunction.
        guest::Address CallReturned = 0;      ///< A kernel calling ReturnedTarget.
        guest::Address ReturnedTarget = 0;    ///< The function to hook with hookReturn.
        guest::Address InstructionLoop = 0;   ///< A kernel looping over HookedInstruction.
        guest::Address HookedInstruction = 0; ///< The instruction to hook with hookInstruction.

        guest::Address Driver = 0;   ///< The macro program, which takes the count of passes.
        std::uint32_t Functions = 0; ///< The macro program's functions, of all tiers.
        std::uint32_t Roots = 0;     ///< The root functions each pass calls.
    };

    /// Generates @p functions random functions from @p seed, the same for the same seed.
    ///
    /// @param functions How many functions the macro program has: a quarter roots, a quarter
    ///                  middles and the rest leaves.
    /// @param seed The seed of every random choice.
    /// @return The program.
    /// @note Throws std::runtime_error where the code cannot be assembled or does not fit
    ///       below .data.
    Program Generate(std::uint32_t functions, std::uint32_t seed);
}
