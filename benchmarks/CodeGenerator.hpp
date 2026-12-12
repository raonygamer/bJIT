#pragma once

#include <bjit/Memory.hpp>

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
        Address ALU = 0;              // a dependent multiply, add, shift and xor chain
        Address MemorySequential = 0; // a dword load a step, through 4 MB
        Address MemoryRandom = 0;     // a dword load at a random place in 16 MB
        Address Branches = 0;         // a branch on a random bit
        Address CallDirect = 0;       // a call to a small function and its return
        Address CallIndirect = 0;     // a call through a table of 16 small functions
        Address StringCopy = 0;       // rep movsd of 64 dwords, within 4 MB
        Address SSE = 0;              // scalar single-precision multiply and add
        Address X87 = 0;              // fild, fmul, fistp through the stack

        // Kernels calling a small function of their own n times: plain, as a host binding,
        // hooked with hookFunction, hooked with hookReturn; and a loop of n iterations
        // whose instruction at HookedInstruction is hooked with hookInstruction.
        Address CallPlain = 0;
        Address CallBound = 0;
        Address BoundTarget = 0;
        Address CallHooked = 0;
        Address HookedTarget = 0;
        Address CallReturned = 0;
        Address ReturnedTarget = 0;
        Address InstructionLoop = 0;
        Address HookedInstruction = 0;

        // The macro program: n passes over every root function, which call into the
        // middle and leaf tiers, directly and through tables; working on the upper half
        // of the working area.
        Address Driver = 0;
        std::uint32_t Functions = 0;
        std::uint32_t Roots = 0;
    };

    // Generates functions random functions from seed, the same for the same seed.
    Program generate(std::uint32_t functions, std::uint32_t seed);
}
