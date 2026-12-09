#include "execute/amd64/FloatState.hpp"

#include "execute/ThreadContext.hpp"

#include <cstddef>

namespace bjit::amd64
{
    namespace
    {
        using namespace asmjit;

        constexpr x86::Gp s_Context = x86::r15;
        constexpr x86::Gp s_Top = x86::r11;
        constexpr x86::Gp s_Scratch = x86::r13;
        constexpr x86::Vec s_Vector = x86::xmm8;

        // FXSAVE's layout: the control and status words, the abridged tag byte, and the
        // x87 registers from ST(0), 16 bytes apart.
        constexpr std::uint32_t ImageStatus = 2;
        constexpr std::uint32_t ImageTags = 4;
        constexpr std::uint32_t ImageRegisters = 32;
        // FNSTENV's, in 64-bit mode: the status word four bytes in.
        constexpr std::uint32_t EnvironmentStatus = 4;
        constexpr std::uint32_t TopShift = 11;
        // C0 to C3 in the status word.
        constexpr std::uint32_t ConditionMask = 0x4700;
        constexpr std::uint32_t RegisterCount = 8;

        x86::Mem field(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(s_Context, static_cast<std::int32_t>(offset), size);
        }

        x86::Mem image(std::uint32_t offset, std::uint32_t size)
        {
            return field(offsetof(ThreadContext, FloatImage) + offset, size);
        }

        // FPR's entry for ST(index), TOP being in s_Top: its address, by s_Scratch.
        x86::Mem physicalOf(x86::Assembler& a, std::uint32_t index)
        {
            a.lea(s_Scratch.r32(), x86::ptr(s_Top, static_cast<std::int32_t>(index)));
            a.and_(s_Scratch.r32(), RegisterCount - 1);
            a.shl(s_Scratch.r32(), 4);
            return x86::ptr(s_Context, s_Scratch, 0, static_cast<std::int32_t>(offsetof(ThreadContext, FPR)), 16);
        }
    }

    void storeX87(x86::Assembler& a)
    {
        a.pushfq();
        a.fxsave64(image(0, 0));
        a.movzx(s_Top.r32(), image(ImageStatus, 2));
        a.shr(s_Top.r32(), TopShift);
        a.and_(s_Top.r32(), RegisterCount - 1);
        a.mov(field(offsetof(ThreadContext, FPUTop), 4), s_Top.r32());
        a.movzx(s_Scratch.r32(), image(ImageTags, 1));
        a.mov(field(offsetof(ThreadContext, FPUTags), 1), s_Scratch.r8());
        for (std::uint32_t i = 0; i < RegisterCount; i++)
        {
            a.movdqu(s_Vector, image(ImageRegisters + i * 16, 16));
            a.movdqu(physicalOf(a, i), s_Vector);
        }
        // Empty, its control word kept.
        a.fninit();
        a.fldcw(image(0, 2));
        a.popfq();
    }

    void loadX87(x86::Assembler& a)
    {
        a.pushfq();
        a.fxsave64(image(0, 0));
        a.mov(s_Top.r32(), field(offsetof(ThreadContext, FPUTop), 4));
        a.and_(s_Top.r32(), RegisterCount - 1);
        a.movzx(s_Scratch.r32(), field(offsetof(ThreadContext, FPUStatus), 2));
        a.and_(s_Scratch.r32(), ConditionMask);
        a.mov(image(ImageStatus, 2), s_Scratch.r16());
        a.mov(s_Scratch.r32(), s_Top.r32());
        a.shl(s_Scratch.r32(), TopShift);
        a.or_(image(ImageStatus, 2), s_Scratch.r16());
        a.movzx(s_Scratch.r32(), field(offsetof(ThreadContext, FPUTags), 1));
        a.mov(image(ImageTags, 1), s_Scratch.r8());
        for (std::uint32_t i = 0; i < RegisterCount; i++)
        {
            a.movdqu(s_Vector, physicalOf(a, i));
            a.movdqu(image(ImageRegisters + i * 16, 16), s_Vector);
        }
        a.fxrstor64(image(0, 0));
        a.popfq();
    }

    void loadConditions(x86::Assembler& a)
    {
        // FNSTENV masks the exceptions after storing; FLDENV puts the control word back.
        a.pushfq();
        a.fnstenv(image(0, 0));
        a.movzx(s_Scratch.r32(), field(offsetof(ThreadContext, FPUStatus), 2));
        a.and_(s_Scratch.r32(), ConditionMask);
        a.movzx(s_Top.r32(), image(EnvironmentStatus, 2));
        a.and_(s_Top.r32(), ~ConditionMask & 0xFFFF);
        a.or_(s_Top.r32(), s_Scratch.r32());
        a.mov(image(EnvironmentStatus, 2), s_Top.r16());
        a.fldenv(image(0, 0));
        a.popfq();
    }

    void storeConditions(x86::Assembler& a)
    {
        a.fnstsw(field(offsetof(ThreadContext, FPUStatus), 2));
    }

    void loadMMX(x86::Assembler& a)
    {
        for (std::uint32_t i = 0; i < RegisterCount; i++)
        {
            a.movq(x86::mm(i), field(offsetof(ThreadContext, MM) + i * 8, 8));
        }
    }

    void storeMMX(x86::Assembler& a)
    {
        for (std::uint32_t i = 0; i < RegisterCount; i++)
        {
            a.movq(field(offsetof(ThreadContext, MM) + i * 8, 8), x86::mm(i));
        }
    }
}
