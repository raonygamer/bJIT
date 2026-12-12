#pragma once

#include <bjit/guest/Memory.hpp>

#include <cstdint>
#include <vector>

namespace bjit::benchmarks
{
    // The benchmark's guest code, generated for i386 at BenchmarkImage::TextAddress. Each
    // entry is cdecl, takes a count at [esp+4] and returns a checksum in EAX.
    struct Program
    {
        std::vector<std::uint8_t> Code;

        // Micro kernels, which read only the lower half of the working area, zero.
        // Of a count n, each does n iterations of one pattern:
        guest::Address ALU = 0;              // a dependent multiply, add, shift and xor chain
        guest::Address MemorySequential = 0; // a dword load a step, through 4 MB
        guest::Address MemoryRandom = 0;     // a dword load at a random place in 16 MB
        guest::Address Branches = 0;         // a branch on a random bit
        guest::Address CallDirect = 0;       // a call to a small function and its return
        guest::Address CallIndirect = 0;     // a call through a table of 16 small functions
        guest::Address StringCopy = 0;       // rep movsd of 64 dwords, within 4 MB
        guest::Address SSE = 0;              // scalar single-precision multiply and add
        guest::Address X87 = 0;              // fild, fmul, fistp through the stack

        // Kernels calling a small function of their own n times: plain, as a host binding,
        // as a host binding that keeps none of BindingTraits, hooked with hookFunction,
        // hooked with hookReturn; and a loop of n iterations
        // whose instruction at HookedInstruction is hooked with hookInstruction.
        guest::Address CallPlain = 0;
        guest::Address CallBound = 0;
        guest::Address BoundTarget = 0;
        guest::Address CallBoundLean = 0;
        guest::Address LeanBoundTarget = 0;
        guest::Address CallHooked = 0;
        guest::Address HookedTarget = 0;
        guest::Address CallReturned = 0;
        guest::Address ReturnedTarget = 0;
        guest::Address InstructionLoop = 0;
        guest::Address HookedInstruction = 0;

        // The macro program: n passes over every root function, which call into the
        // middle and leaf tiers, directly and through tables; working on the upper half
        // of the working area.
        guest::Address Driver = 0;
        std::uint32_t Functions = 0;
        std::uint32_t Roots = 0;
    };

    // Generates functions random functions from seed, the same for the same seed.
    Program generate(std::uint32_t functions, std::uint32_t seed);
}
