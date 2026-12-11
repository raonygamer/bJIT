#pragma once

#include "execute/ThreadContext.hpp"

#include <Zydis/Zydis.h>

#include <cstdint>

// The x87 as directly translated code keeps it on every host, see docs/x87.md: its registers
// are the context's DoubleFPR, binary64s, ST(i) being DoubleFPR[(FPUTop + i) % 8]; TOP is
// FPUTop, the tags FPUTags and C0 to C3 FPUStatus. What a host has no instruction for, and
// the 80-bit and decimal formats, are the host functions here, which translated code calls
// with ST(0) in its register: the stack's cached top, ST0 in the context and XMM8 on amd64,
// stored to DoubleFPR[FPUTop] before and loaded back after.
namespace bjit::x87helpers
{
    // A host function translated code calls for an x87 instruction: the thread's context,
    // and the host pointer of the instruction's memory operand where it has one.
    using Helper = void (*)(ThreadContext& context, std::uint8_t* memory);

    constexpr std::uint16_t C0 = 0x0100;
    constexpr std::uint16_t C1 = 0x0200;
    constexpr std::uint16_t C2 = 0x0400;
    constexpr std::uint16_t C3 = 0x4000;
    constexpr std::uint16_t ConditionBits = C0 | C1 | C2 | C3;
    constexpr std::uint16_t InitialControl = 0x037F;
    // TOP is the status word's bits 11 to 13.
    constexpr std::uint32_t TopShift = 11;
    // The 28-byte environment of 32-bit protected mode: control, status and tag words, each
    // in a doubleword whose upper half is all ones, then the last instruction and operand
    // pointers, kept zero. FNSAVE's image adds the registers, ST(0) first, as f80s.
    constexpr std::uint32_t EnvironmentSize = 28;
    constexpr std::uint32_t ExtendedSize = 10;
    constexpr std::uint32_t SaveSize = EnvironmentSize + 8 * ExtendedSize;

    // ST(i).
    double& st(ThreadContext& context, std::uint32_t i);
    // Pushes value: TOP moves down, and the register it names holds a value.
    void push(ThreadContext& context, double value);
    // Pops: the register at TOP is empty, and TOP moves up.
    void pop(ThreadContext& context);

    // An f80 at memory, rounded to nearest even; and value as an f80, exactly.
    double fromExtended(const std::uint8_t* memory);
    void toExtended(double value, std::uint8_t* memory);

    // The helpers, by the instruction each is.
    void sine(ThreadContext& context, std::uint8_t* memory);
    void cosine(ThreadContext& context, std::uint8_t* memory);
    void sineCosine(ThreadContext& context, std::uint8_t* memory);
    void tangent(ThreadContext& context, std::uint8_t* memory);
    void arcTangent(ThreadContext& context, std::uint8_t* memory);
    void logarithm(ThreadContext& context, std::uint8_t* memory);
    void logarithmPlusOne(ThreadContext& context, std::uint8_t* memory);
    void exponentMinusOne(ThreadContext& context, std::uint8_t* memory);
    void scale(ThreadContext& context, std::uint8_t* memory);
    void partialRemainder(ThreadContext& context, std::uint8_t* memory);
    void partialRemainderNearest(ThreadContext& context, std::uint8_t* memory);
    void examine(ThreadContext& context, std::uint8_t* memory);
    void loadExtended(ThreadContext& context, std::uint8_t* memory);
    void storeExtended(ThreadContext& context, std::uint8_t* memory);
    void storeExtendedPop(ThreadContext& context, std::uint8_t* memory);
    void loadDecimal(ThreadContext& context, std::uint8_t* memory);
    void storeDecimalPop(ThreadContext& context, std::uint8_t* memory);
    void initialize(ThreadContext& context, std::uint8_t* memory);
    void storeEnvironment(ThreadContext& context, std::uint8_t* memory);
    void loadEnvironment(ThreadContext& context, std::uint8_t* memory);
    void save(ThreadContext& context, std::uint8_t* memory);
    void restore(ThreadContext& context, std::uint8_t* memory);
    // Rounds the binary64 in the context's Exchange to an integer, as the control word's
    // rounding control says: FRNDINT's and FIST's, for hosts without an instruction that
    // rounds in a mode it names.
    void roundExchange(ThreadContext& context, std::uint8_t* memory);

    // The i386 condition code an FCMOVcc moves on.
    std::uint32_t moveCondition(ZydisMnemonic mnemonic);

    inline std::uint32_t stackIndex(ZydisRegister reg)
    {
        return static_cast<std::uint32_t>(reg - ZYDIS_REGISTER_ST0);
    }
}
