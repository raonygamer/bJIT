#include "lower/amd64/Host.hpp"

#include "execute/ThreadContext.hpp"
#include "execute/amd64/HostCall.hpp"
#include "lower/amd64/Instruction.hpp"
#include "lower/amd64/Stacking.hpp"
#include "translate/amd64/WriteMarks.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>

namespace bjit::lower::amd64
{
    namespace
    {
        constexpr std::size_t GuestRegisterCount = 8;
        // ESP's number among the guest's registers.
        constexpr std::size_t ESP = 4;

        // What the execution stubs carry, see amd64/ExecutionStubTable.cpp: the guest's
        // registers in the host's of the same numbers, but ESP; XMM0 to XMM7; and the
        // guest's MXCSR in the host's. The x87 control word is the context's alone: the
        // guest's x87 computes on SSE2 (docs/x87.md), and the host's x87 is the host's. EFLAGS has no home: a lowered
        // block's edges have its status flags in the host's (EdgeFlags::Status), which
        // Cover keeps as a flags register, and the rest in the context. Last, the guest's
        // ST(0), the x87 stack's cached top, which the stubs carry in XMM8 (docs/x87.md):
        // the stack's other registers are in the context.
        constexpr std::array<Home, GuestRegisterCount + 8 + 2> makeHomes(bool based) noexcept
        {
            std::array<Home, GuestRegisterCount + 8 + 2> homes{};
            std::size_t count = 0;
            for (std::size_t i = 0; i < GuestRegisterCount; i++)
            {
                const HostRegister reg = i == ESP ? StackPointer : HostRegister{ RegisterClass::General, static_cast<std::uint8_t>(i) };
                // ESP's holds it as a pointer, with the guest's base where addressing is
                // based: whole without one.
                homes[count++] = { reg, static_cast<std::uint32_t>(offsetof(ThreadContext, GPR) + i * 4), 4, i != ESP || !based };
            }
            for (std::size_t i = 0; i < 8; i++)
            {
                homes[count++] = { { RegisterClass::Vector, static_cast<std::uint8_t>(i) }, static_cast<std::uint32_t>(offsetof(ThreadContext, XMM) + i * 16), 16, true };
            }
            homes[count++] = { VectorControl, offsetof(ThreadContext, MXCSR), 4, true };
            homes[count++] = { { RegisterClass::Vector, 8 }, offsetof(ThreadContext, ST0), sizeof(ThreadContext::ST0), true };
            return homes;
        }

        constexpr auto HomeTable = makeHomes(false);
        constexpr auto BasedHomeTable = makeHomes(true);

        constexpr std::array<std::string_view, 16> GeneralNameTable = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
        constexpr std::array<std::string_view, 16> VectorNameTable = { "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15" };
        constexpr std::array<std::string_view, 8> FloatNameTable = { "st0", "st1", "st2", "st3", "st4", "st5", "st6", "st7" };
        constexpr std::array<std::string_view, 1> FlagsNameTable = { "rflags" };
        constexpr std::array<std::string_view, 1> VectorControlNameTable = { "mxcsr" };
        constexpr std::array<std::string_view, 1> FloatControlNameTable = { "fcw" };
        constexpr std::array<std::string_view, 1> FloatStackNameTable = { "x87" };

        // In RegisterClass's order.
        constexpr std::array<std::span<const std::string_view>, RegisterClassCount> NameTable = {
            std::span<const std::string_view>(GeneralNameTable),
            std::span<const std::string_view>(VectorNameTable),
            std::span<const std::string_view>(FloatNameTable),
            std::span<const std::string_view>(FlagsNameTable),
            std::span<const std::string_view>(VectorControlNameTable),
            std::span<const std::string_view>(FloatControlNameTable),
            std::span<const std::string_view>(FloatStackNameTable)
        };

        std::string_view registerName(HostRegister reg)
        {
            const std::span<const std::string_view> names = NameTable[static_cast<std::size_t>(reg.Class)];
            return reg.Number < names.size() ? names[reg.Number] : std::string_view("unknown");
        }

        constexpr Access R = Access::Read;
        constexpr Access W = Access::Write;
        constexpr Access RW = Access::ReadWrite;
        constexpr FlagEffect Leaves = FlagEffect::Leaves;
        constexpr FlagEffect Writes = FlagEffect::Writes;
        constexpr FlagEffect Reads = FlagEffect::Reads;
        constexpr FlagEffect ReadsAndWrites = FlagEffect::ReadsAndWrites;
        // A register or memory; a register; an immediate; a label.
        constexpr OperandKinds Place = RegisterKind | MemoryKind;
        constexpr OperandKinds Reg = RegisterKind;
        constexpr OperandKinds Mem = MemoryKind;
        constexpr OperandKinds Imm = ImmediateKind;
        constexpr OperandKinds Target = LabelKind;
        constexpr RegisterClass Vector = RegisterClass::Vector;
        constexpr RegisterClass General = RegisterClass::General;
        constexpr RegisterClass Float = RegisterClass::Float;
        constexpr RegisterClass Stack = RegisterClass::FloatStack;

        // In Code's order.
        constexpr std::array<HostInstruction, CodeCount> InstructionTable = { {
            { "mov", 2, { W, R }, {}, Leaves, { Place } },
            { "movzx", 2, { W, R }, { 32 }, Leaves, { Reg, Place } },
            { "mov", 2, { RW, R }, {}, Leaves, { Reg, Place | Imm } },
            { "add", 2, { RW, R }, {}, Writes, { Place } },
            { "sub", 2, { RW, R }, {}, Writes, { Place } },
            { "and", 2, { RW, R }, {}, Writes, { Place } },
            { "or", 2, { RW, R }, {}, Writes, { Place } },
            { "xor", 2, { RW, R }, {}, Writes, { Place } },
            { "not", 1, { RW }, {}, Leaves, { Place } },
            { "neg", 1, { RW }, {}, Writes, { Place } },
            { "cmp", 2, { R, R }, {}, Writes, { Place } },
            { "test", 2, { R, R }, {}, Writes, { Place, Reg | Imm } },
            { "test high byte", 2, { R, R }, {}, Writes, { Reg, Imm } },
            { "lahf", 1, { RW }, {}, Reads, { Reg } },
            // Of a register: what the rest of it holds stays, so it is read too.
            { "set", 1, { RW }, { 8 }, Reads, { Reg }, true },
            { "cmov", 2, { RW, R }, {}, Reads, { Reg, Place }, true },
            { "shl", 2, { RW, R }, { 0, 8 }, Writes, { Place, Imm } },
            { "shr", 2, { RW, R }, { 0, 8 }, Writes, { Place, Imm } },
            { "sar", 2, { RW, R }, { 0, 8 }, Writes, { Place, Imm } },
            { "rol", 2, { RW, R }, { 0, 8 }, Writes, { Place, Imm } },
            { "ror", 2, { RW, R }, { 0, 8 }, Writes, { Place, Imm } },
            { "bt", 2, { R, R }, { 0, 8 }, Writes, { Place, Imm } },
            { "adc", 2, { RW, R }, {}, ReadsAndWrites, { Place } },
            { "sbb", 2, { RW, R }, {}, ReadsAndWrites, { Place } },
            { "movsx", 2, { W, R }, { 32 }, Leaves, { Reg, Place } },
            { "movsx64", 2, { W, R }, { 64 }, Leaves, { Reg, Place } },
            { "movsxd", 2, { W, R }, { 64 }, Leaves, { Reg, Place } },
            { "imul", 2, { RW, R }, {}, Writes, { Reg, Place } },
            { "imul by immediate", 3, { W, R, R }, {}, Writes, { Reg, Place, Imm } },
            { "popcnt", 2, { W, R }, {}, Writes, { Reg, Place } },
            { "shlx", 3, { W, R, R }, {}, Leaves, { Reg, Place, Reg } },
            { "shrx", 3, { W, R, R }, {}, Leaves, { Reg, Place, Reg } },
            { "sarx", 3, { W, R, R }, {}, Leaves, { Reg, Place, Reg } },
            { "movss", 2, { RW, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "movsd", 2, { RW, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "pshufd", 3, { W, R, R }, { 0, 0, 8 }, Leaves, { Reg, Place, Imm }, false, { Vector, Vector } },
            { "addss", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "subss", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "mulss", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "divss", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            // What the rest of operand 0 held stays, and is no f32's: written, not read.
            { "sqrtss", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "rcpss", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "rsqrtss", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "minss", 2, { RW, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "maxss", 2, { RW, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "ucomiss", 2, { R, R }, {}, Writes, { Reg, Place }, false, { Vector, Vector } },
            { "cvtsi2ss", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, General } },
            { "cvttss2si", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { General, Vector } },
            { "addsd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "subsd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "mulsd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "divsd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "sqrtsd", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "roundsd", 3, { W, R, R }, { 0, 0, 8 }, Leaves, { Reg, Reg, Imm }, false, { Vector, Vector } },
            { "ucomisd", 2, { R, R }, {}, Writes, { Reg, Place }, false, { Vector, Vector } },
            { "cvtsi2sd", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, General } },
            { "cvttsd2si", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { General, Vector } },
            // As sqrtsd: what the rest of operand 0 held is no value's.
            { "cvtss2sd", 2, { W, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "cvtsd2ss", 2, { W, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "movss", 2, { W, R }, {}, Leaves, { Reg, Mem }, false, { Vector, General } },
            { "movss", 2, { W, R }, {}, Leaves, { Mem, Reg }, false, { General, Vector } },
            { "movsd", 2, { W, R }, {}, Leaves, { Reg, Mem }, false, { Vector, General } },
            { "movsd", 2, { W, R }, {}, Leaves, { Mem, Reg }, false, { General, Vector } },
            { "movups", 2, { W, R }, {}, Leaves, { Reg, Mem }, false, { Vector, General } },
            { "movups", 2, { W, R }, {}, Leaves, { Mem, Reg }, false, { General, Vector } },
            { "movd", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, General } },
            { "movq", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, General } },
            { "movd", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { General, Vector } },
            { "movq", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { General, Vector } },
            { "punpcklqdq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            // pxor of the register with itself, which the encoder names twice.
            { "pxor", 1, { W }, {}, Leaves, { Reg }, false, { Vector } },
            // xor of the register with itself, which the encoder names twice.
            { "xor", 1, { W }, {}, Writes, { Reg } },
            { "addps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "subps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "mulps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "divps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "sqrtps", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "rcpps", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "rsqrtps", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "minps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "maxps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "andps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "orps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "xorps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "andnps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "cmpps", 3, { RW, R, R }, { 0, 0, 8 }, Leaves, { Reg, Reg, Imm }, false, { Vector, Vector } },
            { "shufps", 3, { RW, R, R }, { 0, 0, 8 }, Leaves, { Reg, Reg, Imm }, false, { Vector, Vector } },
            { "unpcklps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "unpckhps", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "movmskps", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { General, Vector } },
            { "paddb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pmullw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pmulhw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pmulhuw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pmaddwd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddsb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddsw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddusb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "paddusw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubsb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubsw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubusb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psubusw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pavgb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pavgw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psadbw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pcmpeqb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pcmpeqw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pcmpeqd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pcmpgtb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pcmpgtw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pcmpgtd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "packsswb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "packssdw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "packuswb", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpcklbw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpcklwd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpckldq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpckhbw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpckhwd", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpckhdq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "punpckhqdq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pminsw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pmaxsw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pminub", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pmaxub", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psllw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pslld", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psllq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psrlw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psrld", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psrlq", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psraw", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "psrad", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Vector, Vector } },
            { "pshuflw", 3, { W, R, R }, { 0, 0, 8 }, Leaves, { Reg, Reg, Imm }, false, { Vector, Vector } },
            { "pextrw", 3, { W, R, R }, { 0, 0, 8 }, Leaves, { Reg, Reg, Imm }, false, { General, Vector } },
            { "pinsrw", 3, { RW, R, R }, { 0, 0, 8 }, Leaves, { Reg, Reg, Imm }, false, { Vector, General } },
            { "cvtdq2ps", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "cvtps2dq", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "cvttps2dq", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Vector, Vector } },
            { "addf80", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Reg }, false, { Float, Float, Float } },
            { "subf80", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Reg }, false, { Float, Float, Float } },
            { "mulf80", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Reg }, false, { Float, Float, Float } },
            { "divf80", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Reg }, false, { Float, Float, Float } },
            { "sqrtf80", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Float, Float } },
            { "negf80", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Float, Float } },
            { "absf80", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Float, Float } },
            { "roundf80", 2, { W, R }, {}, Leaves, { Reg, Reg }, false, { Float, Float } },
            { "itof80", 2, { W, R }, { 80 }, Leaves, { Reg, Reg }, false, { Float, General } },
            { "f80toi", 2, { W, R }, { 0, 80 }, Leaves, { Reg, Reg }, false, { General, Float } },
            { "cmpf80", 2, { R, R }, {}, Writes, { Reg, Reg }, false, { Float, Float } },
            { "loadf80", 2, { W, R }, {}, Leaves, { Reg, Mem }, false, { Float, General } },
            { "storef80", 2, { W, R }, {}, Leaves, { Mem, Reg }, false, { General, Float } },
            { "widenf80", 2, { W, R }, { 80 }, Leaves, { Reg, Reg }, false, { Float, Vector } },
            { "narrowf80", 2, { W, R }, { 0, 80 }, Leaves, { Reg, Reg }, false, { Vector, Float } },
            { "bitsf80", 2, { W, R }, { 80 }, Leaves, { Reg, Reg }, false, { Float, Vector } },
            { "fld", 1, { R }, {}, Leaves, { Mem }, false, {}, 0, 1 },
            { "fstp", 1, { W }, {}, Leaves, { Mem }, false, {}, 1, 0 },
            { "faddp", 0, {}, {}, Leaves, {}, false, {}, 2, 1 },
            { "fsubp", 0, {}, {}, Leaves, {}, false, {}, 2, 1 },
            { "fmulp", 0, {}, {}, Leaves, {}, false, {}, 2, 1 },
            { "fdivp", 0, {}, {}, Leaves, {}, false, {}, 2, 1 },
            { "fsqrt", 0, {}, {}, Leaves, {}, false, {}, 1, 1 },
            { "fchs", 0, {}, {}, Leaves, {}, false, {}, 1, 1 },
            { "fabs", 0, {}, {}, Leaves, {}, false, {}, 1, 1 },
            { "frndint", 0, {}, {}, Leaves, {}, false, {}, 1, 1 },
            { "fild", 1, { R }, {}, Leaves, { Mem }, false, {}, 0, 1 },
            { "fisttp", 1, { W }, {}, Leaves, { Mem }, false, {}, 1, 0 },
            { "fucomip", 0, {}, {}, Writes, {}, false, {}, 2, 1 },
            { "fstp st0", 0, {}, {}, Leaves, {}, false, {}, 1, 0 },
            { "fld st", 1, { R }, { 8 }, Leaves, { Imm }, false, {}, 0, 1 },
            { "fstp st", 1, { R }, { 8 }, Leaves, { Imm }, false, {}, 1, 0 },
            { "fld entry", 2, { RW, R }, { 0, 8 }, Leaves, { Reg, Imm }, false, { Stack } },
            { "fst entry", 2, { RW, R }, { 0, 8 }, Leaves, { Reg, Imm }, false, { Stack } },
            { "fstp entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "ffree entry", 2, { RW, R }, { 0, 8 }, Leaves, { Reg, Imm }, false, { Stack } },
            { "fld entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fild entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fst entry to", 2, { RW, W }, {}, Leaves, { Reg, Reg }, false, { Stack, Vector } },
            { "fxch entry", 2, { RW, R }, { 0, 8 }, Leaves, { Reg, Imm }, false, { Stack } },
            { "fadd entry", 3, { RW, R, R }, { 0, 8, 8 }, Leaves, { Reg, Imm, Imm }, false, { Stack } },
            { "fsub entry", 3, { RW, R, R }, { 0, 8, 8 }, Leaves, { Reg, Imm, Imm }, false, { Stack } },
            { "fsubr entry", 3, { RW, R, R }, { 0, 8, 8 }, Leaves, { Reg, Imm, Imm }, false, { Stack } },
            { "fmul entry", 3, { RW, R, R }, { 0, 8, 8 }, Leaves, { Reg, Imm, Imm }, false, { Stack } },
            { "fdiv entry", 3, { RW, R, R }, { 0, 8, 8 }, Leaves, { Reg, Imm, Imm }, false, { Stack } },
            { "fdivr entry", 3, { RW, R, R }, { 0, 8, 8 }, Leaves, { Reg, Imm, Imm }, false, { Stack } },
            { "fadd entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fsub entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fsubr entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fmul entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fdiv entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fdivr entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "fiadd entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fisub entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fisubr entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fimul entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fidiv entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fidivr entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fchs entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fabs entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fsqrt entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "frndint entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fscale entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fsin entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fcos entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "f2xm1 entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fptan entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fsincos entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fyl2x entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fyl2xp1 entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fpatan entry", 1, { RW }, {}, Leaves, { Reg }, false, { Stack } },
            { "fucomi entry", 2, { RW, R }, { 0, 8 }, Writes, { Reg, Imm }, false, { Stack } },
            { "fcom entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, Vector } },
            { "ficom entry of", 2, { RW, R }, {}, Leaves, { Reg, Place }, false, { Stack, General } },
            { "fnstsw entry to", 2, { RW, W }, { 0, 32 }, Leaves, { Reg, Reg }, false, { Stack, General } },
            { "fist entry to", 2, { RW, W }, { 0, 64 }, Leaves, { Reg, Reg }, false, { Stack, General } },
            { "fistp entry to", 2, { RW, W }, { 0, 64 }, Leaves, { Reg, Reg }, false, { Stack, General } },
            { "fisttp entry to", 2, { RW, W }, { 0, 64 }, Leaves, { Reg, Reg }, false, { Stack, General } },
            { "fst entry to memory", 2, { RW, W }, {}, Leaves, { Reg, Mem }, false, { Stack } },
            { "fist entry to memory", 2, { RW, W }, {}, Leaves, { Reg, Mem }, false, { Stack } },
            { "fistp entry to memory", 2, { RW, W }, {}, Leaves, { Reg, Mem }, false, { Stack } },
            { "fisttp entry to memory", 2, { RW, W }, {}, Leaves, { Reg, Mem }, false, { Stack } },
            { "fnstsw entry to memory", 2, { RW, W }, {}, Leaves, { Reg, Mem }, false, { Stack } },
            { "j", 1, { R }, {}, Reads, { Target }, true },
            { "inc", 1, { RW }, {}, ReadsAndWrites, { Place } },
            { "dec", 1, { RW }, {}, ReadsAndWrites, { Place } },
            { "lea", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Reg } },
            { "lea", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Imm } },
            { "lea scaled", 3, { W, R, R }, {}, Leaves, { Reg, Reg, Imm } },
            { "lea indexed", 4, { W, R, R, R }, {}, Leaves, { Reg, Reg, Reg, Imm } },
            { "shl passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Imm } },
            { "shr passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Imm } },
            { "sar passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Imm } },
            { "rol passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Imm } },
            { "ror passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Imm } },
            { "bt passing", 2, { R, R }, { 0, 8 }, ReadsAndWrites, { Place, Imm } },
            { "bt passing", 2, { R, R }, {}, ReadsAndWrites, { Reg, Reg } },
            { .Name = "div", .OperandCount = 3, .Accesses = { RW, RW, R }, .Widths = {}, .Flags = Writes, .Kinds = { Reg, Reg, Reg }, .Faults = true },
            { .Name = "idiv", .OperandCount = 3, .Accesses = { RW, RW, R }, .Widths = {}, .Flags = Writes, .Kinds = { Reg, Reg, Reg }, .Faults = true },
            { "cdq", 2, { W, R }, {}, Leaves, { Reg, Reg } },
            { "shl passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Reg } },
            { "shr passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Reg } },
            { "sar passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Reg } },
            { "rol passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Reg } },
            { "ror passing", 2, { RW, R }, { 0, 8 }, ReadsAndWrites, { Place, Reg } },
            { "imul passing", 2, { RW, R }, {}, ReadsAndWrites, { Reg, Place } },
            { "shl by cl", 2, { RW, R }, { 0, 8 }, Writes, { Place, Reg } },
            { "shr by cl", 2, { RW, R }, { 0, 8 }, Writes, { Place, Reg } },
            { "sar by cl", 2, { RW, R }, { 0, 8 }, Writes, { Place, Reg } },
            { "sbb itself", 1, { W }, {}, ReadsAndWrites, { Reg } },
            { "btr", 2, { RW, R }, {}, Writes, { Reg, Reg } },
            { "bts", 2, { RW, R }, {}, Writes, { Reg, Reg } },
            { "btc", 2, { RW, R }, {}, Writes, { Reg, Reg } },
            { "rep stos", 4, { RW, RW, R, W }, { 64, 64 }, Writes, { Reg, Reg, Reg, Place } },
            { "rep movs", 4, { RW, RW, RW, W }, { 64, 64, 64 }, Writes, { Reg, Reg, Reg, Place } },
            { "rep stos down where", 4, { RW, RW, R, W }, { 64, 64 }, Reads, { Reg, Reg, Reg, Place }, true },
            { "rep movs down where", 4, { RW, RW, RW, W }, { 64, 64, 64 }, Reads, { Reg, Reg, Reg, Place }, true },
            { "mark pages", 4, { RW, R, R, W }, { 0, 0, 64, 8 }, Writes, { Reg, Reg, Reg | Imm, Place } },
            { "readflags", 1, { W }, { 64 }, Reads, { Reg } },
            { "writeflags", 1, { R }, { 64 }, Writes, { Reg } },
            { "enterflags", 0, {}, {}, Writes, {} },
            { "leaveflags", 0, {}, {}, Reads, {} },
            { "imageflags", 1, { W }, { 64 }, Reads, { Reg } },
        } };

        // In Condition's order.
        constexpr std::array<std::string_view, ConditionCount> ConditionNameTable = { "o", "no", "b", "nb", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "nl", "le", "g" };

        // The register zeroed by a mov, which leaves the flags, and its low byte set by
        // the condition.
        void makeValue(Builder& out, std::uint32_t value, std::uint8_t condition, std::uint32_t flags, std::uint32_t operation)
        {
            out.host(codeOf(Code::Mov), 32, { virtualOperand(value, Access::Write), immediateOperand(0) }, operation);
            out.conditional(codeOf(Code::Set), condition, 8, { virtualOperand(value, Access::ReadWrite) }, operation, flags);
        }

        // The register anded with itself: not equal to zero where it is set.
        void testValue(Builder& out, std::uint32_t value, std::uint32_t operation)
        {
            out.host(codeOf(Code::Test), 32, { virtualOperand(value, Access::Read), virtualOperand(value, Access::Read) }, operation);
        }

        void makeFlags(Builder& out, std::uint32_t value, std::uint32_t flags, std::uint32_t operation)
        {
            out.needing(flags, codeOf(Code::ReadFlags), 64, { virtualOperand(value, Access::Write) }, operation);
        }

        void restoreFlags(Builder& out, std::uint32_t value, std::uint32_t flags, std::uint32_t operation)
        {
            if (flags == NoRegister)
            {
                out.host(codeOf(Code::WriteFlags), 64, { virtualOperand(value, Access::Read) }, operation);
                return;
            }
            out.leaving(flags, codeOf(Code::WriteFlags), 64, { virtualOperand(value, Access::Read) }, operation);
        }

        // The context's status bits, the host's direction flag clear as the stubs keep it,
        // made the flags by POPFQ: the bits the host's other flags are at are zero, which
        // POPFQ takes as they are or leaves as they were.
        void loadStatus(Builder& out, std::uint32_t offset, std::uint32_t flags, std::uint32_t operation)
        {
            const std::uint32_t bits = out.add(bil::Type::I32);
            out.host(codeOf(Code::Mov), 32, { virtualOperand(bits, Access::Write), memoryOperand(hostMemory(Context, static_cast<std::int32_t>(offset), 4), Access::Read) }, operation);
            out.host(codeOf(Code::And), 32, { virtualOperand(bits, Access::ReadWrite), immediateOperand(bil::StatusMask) }, operation);
            out.leaving(flags, codeOf(Code::WriteFlags), 64, { virtualOperand(bits, Access::Read) }, operation);
        }

        // The flags register's status bits into the context's, the others there as they
        // were.
        void storeStatus(Builder& out, std::uint32_t offset, std::uint32_t flags, std::uint32_t operation)
        {
            const std::uint32_t bits = out.add(bil::Type::I64);
            const Memory home = hostMemory(Context, static_cast<std::int32_t>(offset), 4);
            makeFlags(out, bits, flags, operation);
            out.host(codeOf(Code::And), 32, { virtualOperand(bits, Access::ReadWrite), immediateOperand(bil::StatusMask) }, operation);
            out.host(codeOf(Code::And), 32, { memoryOperand(home, Access::ReadWrite), immediateOperand(static_cast<std::int32_t>(~bil::StatusMask)) }, operation);
            out.host(codeOf(Code::Or), 32, { memoryOperand(home, Access::ReadWrite), virtualOperand(bits, Access::Read) }, operation);
        }

        // The image's bits at mask, moved by distance, in a register of their own: shifted
        // down before they are masked, so that the mask is a byte's where they end in one.
        std::uint32_t maskImage(Builder& out, std::uint32_t image, std::int64_t mask, std::int32_t distance, std::uint32_t operation)
        {
            const std::uint32_t placed = out.add(bil::Type::I32);
            out.copy(virtualOperand(placed, Access::Write), virtualOperand(image, Access::Read), operation);
            if (distance < 0)
            {
                out.host(codeOf(Code::ShiftRight), 32, { virtualOperand(placed, Access::ReadWrite), immediateOperand(-distance) }, operation);
                out.host(codeOf(Code::And), 32, { virtualOperand(placed, Access::ReadWrite), immediateOperand(mask >> -distance) }, operation);
                return placed;
            }
            out.host(codeOf(Code::And), 32, { virtualOperand(placed, Access::ReadWrite), immediateOperand(mask) }, operation);
            if (distance > 0)
            {
                out.host(codeOf(Code::ShiftLeft), 32, { virtualOperand(placed, Access::ReadWrite), immediateOperand(distance) }, operation);
            }
            return placed;
        }

        // The values gathered in one register, each shifted to its bit, then the byte's
        // bits cleared by an and and set by an or: two instructions on the byte, however
        // many bits. The bits of one flags image, each as far from its bit there, are
        // masked and shifted once; constant ones are the or's immediate, or no more than
        // the and.
        void writeBits(Builder& out, std::uint32_t offset, std::span<const StateBit> bits, std::uint32_t operation)
        {
            const Memory byte = hostMemory(Context, static_cast<std::int32_t>(offset), 1);
            std::uint32_t gathered = NoRegister;
            std::int64_t others = 0xFF;
            std::int64_t set = 0;
            const auto gather = [&](std::uint32_t placed)
            {
                if (gathered == NoRegister)
                {
                    gathered = placed;
                    return;
                }
                out.host(codeOf(Code::Or), 32, { virtualOperand(gathered, Access::ReadWrite), virtualOperand(placed, Access::Read) }, operation);
            };
            std::array<bool, 8> taken{};
            for (std::size_t at = 0; at < bits.size(); at++)
            {
                const StateBit& bit = bits[at];
                others &= ~(std::int64_t{ 1 } << bit.Bit);
                if (bit.Value == NoRegister && bit.Image == NoRegister)
                {
                    set |= bit.Constant ? std::int64_t{ 1 } << bit.Bit : 0;
                    continue;
                }
                if (bit.Value != NoRegister)
                {
                    const std::uint32_t placed = out.add(bil::Type::I8);
                    out.copy(virtualOperand(placed, Access::Write), virtualOperand(bit.Value, Access::Read), operation);
                    if (bit.Bit != 0)
                    {
                        out.host(codeOf(Code::ShiftLeft), 32, { virtualOperand(placed, Access::ReadWrite), immediateOperand(bit.Bit) }, operation);
                    }
                    gather(placed);
                    continue;
                }
                if (at < taken.size() && taken[at])
                {
                    continue;
                }
                // Every bit of the image as far from its own.
                const std::int32_t distance = static_cast<std::int32_t>(bit.Bit) - static_cast<std::int32_t>(bit.ImageBit);
                std::int64_t mask = 0;
                for (std::size_t other = at; other < bits.size(); other++)
                {
                    const StateBit& same = bits[other];
                    if (same.Value == NoRegister && same.Image == bit.Image && static_cast<std::int32_t>(same.Bit) - static_cast<std::int32_t>(same.ImageBit) == distance)
                    {
                        mask |= std::int64_t{ 1 } << same.ImageBit;
                        if (other < taken.size())
                        {
                            taken[other] = true;
                        }
                    }
                }
                gather(maskImage(out, bit.Image, mask, distance, operation));
            }
            out.host(codeOf(Code::And), 8, { memoryOperand(byte, Access::ReadWrite), immediateOperand(others) }, operation);
            if (gathered == NoRegister)
            {
                if (set != 0)
                {
                    out.host(codeOf(Code::Or), 8, { memoryOperand(byte, Access::ReadWrite), immediateOperand(set) }, operation);
                }
                return;
            }
            if (set != 0)
            {
                out.host(codeOf(Code::Or), 32, { virtualOperand(gathered, Access::ReadWrite), immediateOperand(set) }, operation);
            }
            out.host(codeOf(Code::Or), 8, { memoryOperand(byte, Access::ReadWrite), virtualOperand(gathered, Access::Read) }, operation);
        }

        // LAHF: the flags register's SF, ZF, AF, PF and CF in the register's bits 8 to 15.
        void imageFlags(Builder& out, std::uint32_t value, std::uint32_t flags, std::uint32_t operation)
        {
            out.needing(flags, codeOf(Code::ImageFlags), 64, { virtualOperand(value, Access::Write) }, operation);
        }

        std::uint8_t opposite(std::uint8_t condition)
        {
            return conditionOf(oppositeOf(static_cast<Condition>(condition)));
        }

        // The convention's general and XMM registers, and XMM8 as the guest's ST(0); the flags
        // and the x87 registers, which no convention keeps; and not the control registers,
        // which every one does.
        bool clobbered(HostRegister reg)
        {
            constexpr std::array<bool, RegisterClassCount> AlwaysTable = { false, false, true, true, false, false, false };
            constexpr std::uint8_t StackTop = 8;
            if (reg.Class == RegisterClass::FloatStack)
            {
                return std::ranges::find(bjit::amd64::hostClobberedVector(), StackTop) != bjit::amd64::hostClobberedVector().end();
            }
            if (reg.Class != RegisterClass::General && reg.Class != RegisterClass::Vector)
            {
                return AlwaysTable[static_cast<std::size_t>(reg.Class)];
            }
            const std::span<const std::uint8_t> changed = reg.Class == RegisterClass::General ? bjit::amd64::hostClobberedGeneral() : bjit::amd64::hostClobberedVector();
            return std::ranges::find(changed, reg.Number) != changed.end();
        }

        // Registers no edge has guest state in, and that are no part's home, so a part
        // may stay in its home through a block: R8, R11, R12 and R13, and XMM9 to XMM12; XMM8
        // is the guest's ST(0).
        // R10 is the write marks' map, which translated code keeps as the direct
        // translator does, R14 the exit target and the encoder's scratch, R15 the context.
        // Where addressing is based, R12 is the guest's base, and R10 the temporary
        // instead: the marks' map is loaded where it is used.
        constexpr std::array<HostRegister, MaxOperandCount> GeneralTemporaryTable = { { { RegisterClass::General, 8 }, { RegisterClass::General, 11 }, { RegisterClass::General, 12 }, { RegisterClass::General, 13 } } };
        constexpr std::array<HostRegister, MaxOperandCount> BasedGeneralTemporaryTable = { { { RegisterClass::General, 8 }, { RegisterClass::General, 10 }, { RegisterClass::General, 11 }, { RegisterClass::General, 13 } } };
        constexpr HostRegister MarkMap{ RegisterClass::General, 10 };
        static_assert(MarkMap.Number == marks::Map.id());
        constexpr std::array<HostRegister, MaxOperandCount> VectorTemporaryTable = { { { RegisterClass::Vector, 9 }, { RegisterClass::Vector, 10 }, { RegisterClass::Vector, 11 }, { RegisterClass::Vector, 12 } } };

        constexpr Host describe(std::span<const Home> homes, bool based) noexcept
        {
            return {
                .Name = "amd64",
                .Instructions = InstructionTable,
                .Conditions = ConditionNameTable,
                .MakeValue = &makeValue,
                .TestValue = &testValue,
                .ValueSet = conditionOf(Condition::NotEqual),
                .MakeFlags = &makeFlags,
                .RestoreFlags = &restoreFlags,
                .ImageFlags = &imageFlags,
                .ImageBits = 0xD5,
                .ImageShift = 8,
                .LoadStatus = &loadStatus,
                .StoreStatus = &storeStatus,
                .EnterFlags = codeOf(Code::EnterFlags),
                .LeaveFlags = codeOf(Code::LeaveFlags),
                .WriteBits = &writeBits,
                .Opposite = &opposite,
                .Stack = &stack,
                .StackDepth = static_cast<std::uint8_t>(FloatNameTable.size()),
                .Temporaries = { std::span<const HostRegister>(based ? BasedGeneralTemporaryTable : GeneralTemporaryTable), std::span<const HostRegister>(VectorTemporaryTable), {}, {}, {}, {}, {} },
                .Context = Context,
                .ExitTarget = ExitTarget,
                .MarkMap = based ? std::nullopt : std::optional(MarkMap),
                .Homes = homes,
                .HomeIndex = homeIndexTable(homes),
                .VectorControl = { VectorControl, offsetof(ThreadContext, HostMXCSR), 4, true },
                .FloatControl = { FloatControl, offsetof(ThreadContext, HostFPUControl), 2, true },
                .Clobbered = &clobbered,
                .RegisterName = &registerName
            };
        }

        constexpr Host Description = describe(HomeTable, false);
        constexpr Host BasedDescription = describe(BasedHomeTable, true);
    }

    const Host& host(bool based) noexcept
    {
        return based ? BasedDescription : Description;
    }
}
