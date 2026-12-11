#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <asmjit/x86.h>

#include <bit>
#include <cstdint>
#include <functional>
#include <limits>
#include <print>
#include <string>
#include <string_view>
#include <vector>

// SSE, MMX and x87 instructions, case by case: each runs as a program of its own, which reads
// its inputs through ESI and writes its results through EDI, and the results are compared
// with what an i386 leaves. On amd64 hosts the instructions run as they are, on others as
// the translation implements them, the x87 one in double precision, as the guest's control
// word, double precision, asks.
namespace bjit::tests
{
    namespace
    {
        namespace x86 = asmjit::x86;
        using A = x86::Assembler;

        // Where the cases' inputs, results and scratch memory are: .data, past what the image
        // puts there.
        constexpr Address Inputs = SyntheticXBE::DataAddress + 0x100;
        constexpr Address Results = Inputs + 0x80;
        constexpr Address Scratch = Inputs + 0x100;

        std::uint32_t bits(float value)
        {
            return std::bit_cast<std::uint32_t>(value);
        }

        // A double as two dwords, low first.
        std::vector<std::uint32_t> bits(double value)
        {
            const auto all = std::bit_cast<std::uint64_t>(value);
            return { static_cast<std::uint32_t>(all), static_cast<std::uint32_t>(all >> 32) };
        }

        std::vector<std::uint32_t> join(std::initializer_list<std::vector<std::uint32_t>> parts)
        {
            std::vector<std::uint32_t> all;
            for (const std::vector<std::uint32_t>& part : parts)
            {
                all.insert(all.end(), part.begin(), part.end());
            }
            return all;
        }

        x86::Mem in(std::int32_t index, std::uint32_t size = 4)
        {
            return x86::ptr(x86::esi, index * 4, size);
        }

        x86::Mem out(std::int32_t index, std::uint32_t size = 4)
        {
            return x86::ptr(x86::edi, index * 4, size);
        }

        // Stores EFLAGS' CF, PF, ZF, SF and OF at out(index). Uses EAX.
        void storeFlags(A& a, std::int32_t index)
        {
            a.pushfd();
            a.pop(x86::eax);
            a.and_(x86::eax, 0x8C5);
            a.mov(out(index), x86::eax);
        }

        // Stores the x87 status word's C0 to C3 and TOP at out(index): the exception flags
        // are not kept. Uses EAX.
        void storeStatus(A& a, std::int32_t index)
        {
            a.fnstsw(x86::ax);
            a.and_(x86::eax, 0x7F00);
            a.mov(out(index), x86::eax);
        }

        // Sets CF, PF, ZF, SF and OF, and AF.
        void setFlags(A& a)
        {
            a.push(0x8D7);
            a.popfd();
        }

        void expect(std::string_view name, const std::vector<std::uint32_t>& inputs, const std::function<void(A&)>& code, const std::vector<std::uint32_t>& expected)
        {
            asmjit::CodeHolder holder;
            holder.init(asmjit::Environment(asmjit::Arch::kX86));
            A a(&holder);
            a.mov(x86::esi, Inputs);
            a.mov(x86::edi, Results);
            a.mov(x86::ebx, Scratch);
            code(a);
            a.ret();
            const asmjit::CodeBuffer& buffer = holder.text_section()->buffer();
            const std::vector<std::uint8_t> bytes(buffer.data(), buffer.data() + buffer.size());
            BJIT_CHECK(bytes.size() <= SyntheticXBE::TextSize);

            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(bytes)).value()));
            for (std::size_t i = 0; i < inputs.size(); i++)
            {
                store<std::uint32_t>(Inputs + static_cast<Address>(i * 4), inputs[i]);
            }
            for (std::size_t i = 0; i < 32; i++)
            {
                store<std::uint32_t>(Results + static_cast<Address>(i * 4), 0);
            }
            const auto stop = tests::run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            if (!stop || stop->Reason != StopReason::ThreadExit)
            {
                std::println(stderr, "{}: stopped at {:#x}", name, stop ? stop->Registers.EIP : 0);
                return;
            }
            std::vector<std::uint32_t> results;
            for (std::size_t i = 0; i < expected.size() || (expected.empty() && i < 32); i++)
            {
                results.push_back(load<std::uint32_t>(Results + static_cast<Address>(i * 4)));
            }
            if (results != expected)
            {
                std::string list;
                for (std::size_t i = 0; i < results.size(); i++)
                {
                    const bool differs = i >= expected.size() || results[i] != expected[i];
                    list += std::format("{}{:#010x}{}", i == 0 ? "" : ", ", results[i], differs ? "*" : "");
                }
                std::println(stderr, "{}: {}", name, list);
            }
            BJIT_CHECK(results == expected);
        }

        const float NaN = std::numeric_limits<float>::quiet_NaN();
        const double DoubleNaN = std::numeric_limits<double>::quiet_NaN();

        const TestCase s_ScalarSingle("SSE scalar arithmetic leaves i386 results and keeps the upper lanes", []
        {
            expect("scalar", { bits(1.5f), bits(-2.25f), bits(3.0f), bits(0.1f) }, [](A& a)
            {
                a.movss(x86::xmm0, in(0));
                a.movss(x86::xmm1, in(1));
                a.movaps(x86::xmm2, x86::xmm0);
                a.addss(x86::xmm2, x86::xmm1);
                a.movss(out(0), x86::xmm2);
                a.movaps(x86::xmm2, x86::xmm0);
                a.subss(x86::xmm2, in(2));
                a.movss(out(1), x86::xmm2);
                a.movaps(x86::xmm2, x86::xmm1);
                a.mulss(x86::xmm2, in(3));
                a.movss(out(2), x86::xmm2);
                a.movaps(x86::xmm2, x86::xmm0);
                a.divss(x86::xmm2, in(3));
                a.movss(out(3), x86::xmm2);
                a.sqrtss(x86::xmm2, in(2));
                a.movss(out(4), x86::xmm2);
                a.movups(x86::xmm3, in(0, 16));
                a.movss(x86::xmm3, x86::xmm1);
                a.movups(out(5, 16), x86::xmm3);
                a.movups(x86::xmm3, in(0, 16));
                a.movss(x86::xmm3, in(2));
                a.movups(out(9, 16), x86::xmm3);
            }, { 0xbf400000, 0xbfc00000, 0xbe666667, 0x41700000, 0x3fddb3d7, 0xc0100000, 0xc0100000, 0x40400000, 0x3dcccccd, 0x40400000, 0x00000000, 0x00000000, 0x00000000 });
        });

        // An x87 result stored as a single and read back by SSE arithmetic in one block: the
        // lowering keeps the read memory where its x87 conversion keeps the operation off the vector
        // path.
        const TestCase s_ScalarAfterX87("SSE scalar arithmetic reads memory an x87 store just wrote", []
        {
            expect("scalar after x87", { bits(0.5f), bits(0.866f), bits(1.5707964f) }, [](A& a)
            {
                a.fld(in(0));
                a.fld(in(1));
                a.fpatan();
                a.fstp(x86::dword_ptr(x86::ebx));
                a.movss(x86::xmm0, in(2));
                a.subss(x86::xmm0, x86::dword_ptr(x86::ebx));
                a.movss(out(1), x86::xmm0);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.mov(out(0), x86::eax);
            }, { 0x3f060b67, 0x3f860a28 });
            // Singles the x87 rounded, which the passes forward from the stores to SSE's
            // operands: FSTP's rounding, then MULSS and COMISS on it.
            expect("mulss and comiss after x87", { bits(-2.5f), bits(1.5f) }, [](A& a)
            {
                a.fld(in(0));
                a.fabs();
                a.fstp(x86::dword_ptr(x86::ebx));
                a.fld(in(1));
                a.fabs();
                a.fstp(x86::dword_ptr(x86::ebx, 4));
                a.movss(x86::xmm0, x86::dword_ptr(x86::ebx));
                a.mulss(x86::xmm0, x86::dword_ptr(x86::ebx, 4));
                a.movss(out(0), x86::xmm0);
                a.movss(x86::xmm1, x86::dword_ptr(x86::ebx));
                a.comiss(x86::xmm1, x86::dword_ptr(x86::ebx, 4));
                a.seta(x86::al);
                a.movzx(x86::eax, x86::al);
                a.mov(out(1), x86::eax);
            }, { 0x40700000, 1 });
            // The control word FSTCW saved, read after FLDCW changed it, as the MSVC runtime's
            // _controlfp does: the passes forward the read to the word as it was.
            expect("fstcw; fldcw; movsx", { 0x027F }, [](A& a)
            {
                a.fldcw(x86::word_ptr(x86::esi));
                a.fstcw(x86::word_ptr(x86::ebx));
                a.mov(x86::ax, x86::word_ptr(x86::ebx));
                a.or_(x86::ax, 0x0C00);
                a.mov(x86::word_ptr(x86::ebx, 4), x86::ax);
                a.fldcw(x86::word_ptr(x86::ebx, 4));
                a.movsx(x86::eax, x86::word_ptr(x86::ebx));
                a.mov(out(0), x86::eax);
                a.fstcw(x86::word_ptr(x86::ebx, 8));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx, 8));
                a.mov(out(1), x86::eax);
                a.fldcw(x86::word_ptr(x86::ebx));
            }, { 0x027F, 0x0E7F });
        });

        const TestCase s_PackedSingle("SSE packed arithmetic and shuffles leave i386 results", []
        {
            expect("packed", { bits(1.0f), bits(2.0f), bits(3.0f), bits(4.0f), bits(10.0f), bits(20.0f), bits(30.0f), bits(40.0f) }, [](A& a)
            {
                a.movups(x86::xmm0, in(0, 16));
                a.movups(x86::xmm1, in(4, 16));
                const auto with = [&](std::int32_t index, auto operation)
                {
                    a.movaps(x86::xmm2, x86::xmm0);
                    operation();
                    a.movups(out(index, 16), x86::xmm2);
                };
                with(0, [&]
                {
                    a.addps(x86::xmm2, x86::xmm1);
                });
                with(4, [&]
                {
                    a.shufps(x86::xmm2, x86::xmm1, 0x1B);
                });
                with(8, [&]
                {
                    a.unpcklps(x86::xmm2, x86::xmm1);
                });
                with(12, [&]
                {
                    a.unpckhps(x86::xmm2, x86::xmm1);
                });
                with(16, [&]
                {
                    a.movhlps(x86::xmm2, x86::xmm1);
                });
                with(20, [&]
                {
                    a.movlhps(x86::xmm2, x86::xmm1);
                });
                with(24, [&]
                {
                    a.subps(x86::xmm2, x86::xmm1);
                    a.divps(x86::xmm2, x86::xmm0);
                    a.mulps(x86::xmm2, in(4, 16));
                });
                a.shufps(x86::xmm0, x86::xmm0, 0x93);
                a.movups(out(28, 16), x86::xmm0);
            }, { 0x41300000, 0x41b00000, 0x42040000, 0x42300000, 0x40800000, 0x40400000, 0x41a00000, 0x41200000, 0x3f800000, 0x41200000, 0x40000000, 0x41a00000, 0x40400000, 0x41f00000, 0x40800000, 0x42200000, 0x41f00000, 0x42200000, 0x40400000, 0x40800000, 0x3f800000, 0x40000000, 0x41200000, 0x41a00000, 0xc2b40000, 0xc3340000, 0xc3870000, 0xc3b40000, 0x40800000, 0x3f800000, 0x40000000, 0x40400000 });
        });

        // Each lane rounds as MXCSR says, as the scalar forms do: toward zero where to nearest
        // would differ, and tiny products flushed to zero.
        const TestCase s_PackedSingleRounding("SSE packed arithmetic rounds in MXCSR", []
        {
            expect("packed rounding", { bits(-1.0f), bits(1.5f), bits(1.0f), bits(5.0f), 0x33000000, 0x3F800001, bits(3.0f), bits(2.0f), 0x7F80, 0x9F80, 0x1F80, 0x00800001, bits(1.0f), 0x80800001, bits(2.0f), bits(0.5f), bits(0.5f), bits(0.5f), bits(0.5f), bits(5.0f), bits(2.0f), bits(4.0f), bits(0.25f) }, [](A& a)
            {
                a.ldmxcsr(in(8));
                a.movups(x86::xmm0, in(0, 16));
                a.movups(x86::xmm1, in(4, 16));
                const auto with = [&](std::int32_t index, auto operation)
                {
                    a.movaps(x86::xmm2, x86::xmm0);
                    operation();
                    a.movups(out(index, 16), x86::xmm2);
                };
                with(0, [&]
                {
                    a.addps(x86::xmm2, x86::xmm1);
                });
                with(4, [&]
                {
                    a.subps(x86::xmm2, x86::xmm1);
                });
                with(8, [&]
                {
                    a.mulps(x86::xmm2, in(4, 16));
                });
                with(12, [&]
                {
                    a.divps(x86::xmm2, x86::xmm1);
                });
                a.movups(x86::xmm6, in(19, 16));
                a.sqrtps(x86::xmm3, x86::xmm6);
                a.movups(out(16, 16), x86::xmm3);
                a.ldmxcsr(in(9));
                a.movups(x86::xmm4, in(11, 16));
                a.movups(x86::xmm6, in(15, 16));
                a.movaps(x86::xmm5, x86::xmm4);
                a.mulps(x86::xmm5, x86::xmm6);
                a.movups(out(20, 16), x86::xmm5);
                a.ldmxcsr(in(10));
                a.mulps(x86::xmm4, x86::xmm6);
                a.movups(out(24, 16), x86::xmm4);
            }, { 0xbf7fffff, 0x40200000, 0x40800000, 0x40e00000, 0xbf800000, 0x3efffffc, 0xc0000000, 0x40400000, 0xb3000000, 0x3fc00001, 0x40400000, 0x41200000, 0xcc000000, 0x3fbffffe, 0x3eaaaaaa, 0x40200000, 0x400f1bbc, 0x3fb504f3, 0x40000000, 0x3f000000, 0x00000000, 0x3f000000, 0x80000000, 0x3f800000, 0x00400000, 0x3f000000, 0x80400000, 0x3f800000 });
        });

        const TestCase s_LogicCompare("SSE logic, MIN, MAX, CMP and MOVMSKPS leave i386 results, NaN as the i386 takes it", []
        {
            expect("logic", { bits(1.0f), bits(-0.0f), bits(NaN), bits(5.0f), bits(2.0f), bits(0.0f), bits(3.0f), bits(NaN) }, [](A& a)
            {
                a.movups(x86::xmm0, in(0, 16));
                a.movups(x86::xmm1, in(4, 16));
                const auto with = [&](std::int32_t index, auto operation)
                {
                    a.movaps(x86::xmm2, x86::xmm0);
                    operation();
                    a.movups(out(index, 16), x86::xmm2);
                };
                with(0, [&]
                {
                    a.minps(x86::xmm2, x86::xmm1);
                });
                with(4, [&]
                {
                    a.maxps(x86::xmm2, x86::xmm1);
                });
                with(8, [&]
                {
                    a.cmpps(x86::xmm2, x86::xmm1, 1);
                });
                with(12, [&]
                {
                    a.cmpps(x86::xmm2, x86::xmm1, 3);
                });
                with(16, [&]
                {
                    a.cmpps(x86::xmm2, x86::xmm1, 6);
                });
                with(20, [&]
                {
                    a.andnps(x86::xmm2, x86::xmm1);
                });
                with(24, [&]
                {
                    a.minss(x86::xmm2, in(6));
                    a.maxss(x86::xmm2, x86::xmm1);
                    a.cmpss(x86::xmm2, in(4), 2);
                });
                a.movmskps(x86::eax, x86::xmm0);
                a.mov(out(28), x86::eax);
                a.xorps(x86::xmm0, x86::xmm1);
                a.orps(x86::xmm0, x86::xmm1);
                a.andps(x86::xmm0, in(0, 16));
                a.movlps(out(29, 8), x86::xmm0);
            }, { 0x3f800000, 0x00000000, 0x40400000, 0x7fc00000, 0x40000000, 0x00000000, 0x40400000, 0x7fc00000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x40000000, 0x00000000, 0x00000000, 0x3f400000, 0xffffffff, 0x80000000, 0x7fc00000, 0x40a00000, 0x00000002, 0x3f800000, 0x80000000 });
        });

        const TestCase s_Conversions("SSE conversions round as MXCSR says and give the integer indefinite where they do not fit", []
        {
            expect("conversions", { bits(1.5f), bits(-2.5f), bits(3e9f), bits(NaN), bits(2.5f), bits(-1e10f), 7, 0xFFFFFFFD, 0x3F80, 0x1F80 }, [](A& a)
            {
                const auto truncate = [&](std::int32_t from, std::int32_t to)
                {
                    a.cvttss2si(x86::eax, in(from));
                    a.mov(out(to), x86::eax);
                };
                const auto round = [&](std::int32_t from, std::int32_t to)
                {
                    a.cvtss2si(x86::eax, in(from));
                    a.mov(out(to), x86::eax);
                };
                truncate(0, 0);
                truncate(1, 1);
                truncate(2, 2);
                truncate(3, 3);
                round(4, 4);
                round(1, 5);
                round(5, 6);
                // But its exception flags, which are not kept.
                a.stmxcsr(out(7));
                a.and_(out(7), 0xFFC0);
                a.ldmxcsr(in(8));
                round(0, 8);
                a.cvtsi2ss(x86::xmm0, in(6));
                a.movss(out(9), x86::xmm0);
                a.ldmxcsr(in(9));
                a.movq(x86::mm0, in(6, 8));
                a.cvtpi2ps(x86::xmm1, x86::mm0);
                a.movlps(out(10, 8), x86::xmm1);
                a.cvtps2pi(x86::mm1, in(0, 8));
                a.movq(out(12, 8), x86::mm1);
                a.cvttps2pi(x86::mm2, in(2, 8));
                a.movq(out(14, 8), x86::mm2);
                a.mov(x86::ecx, -5);
                a.cvtsi2ss(x86::xmm2, x86::ecx);
                a.movss(out(16), x86::xmm2);
                a.emms();
            }, { 0x00000001, 0xfffffffe, 0x80000000, 0x80000000, 0x00000002, 0xfffffffe, 0x80000000, 0x00001f80, 0x00000001, 0x40e00000, 0x40e00000, 0xc0400000, 0x00000002, 0xfffffffe, 0x80000000, 0x80000000, 0xc0a00000 });
        });

        const TestCase s_CompareFlags("COMISS and UCOMISS set ZF, PF and CF as the i386 does, and clear OF and SF", []
        {
            expect("comiss", { bits(1.0f), bits(2.0f), bits(NaN) }, [](A& a)
            {
                const auto compare = [&](std::int32_t lhs, std::int32_t rhs, std::int32_t to, bool unordered)
                {
                    a.movss(x86::xmm0, in(lhs));
                    setFlags(a);
                    unordered ? a.ucomiss(x86::xmm0, in(rhs)) : a.comiss(x86::xmm0, in(rhs));
                    storeFlags(a, to);
                };
                compare(0, 1, 0, false);
                compare(1, 0, 1, false);
                compare(0, 0, 2, true);
                compare(0, 2, 3, true);
                compare(2, 2, 4, false);
            }, { 0x00000001, 0x00000000, 0x00000040, 0x00000045, 0x00000045 });
        });

        const TestCase s_KeptFlags("SSE, MMX and x87 instructions that leave EFLAGS keep them", []
        {
            expect("kept flags", { bits(1.5f), bits(NaN), 3, 0, 0x0E7F }, [](A& a)
            {
                setFlags(a);
                a.movss(x86::xmm0, in(0));
                a.minss(x86::xmm0, in(1));
                a.cmpss(x86::xmm0, in(1), 0);
                a.cvttss2si(x86::eax, in(1));
                a.cvtss2si(x86::eax, in(0));
                a.cvtps2pi(x86::mm0, in(0, 8));
                a.psraw(x86::mm0, in(2, 8));
                // MMX leaves the x87 registers full on the i386.
                a.emms();
                a.fld(in(0));
                a.fcom(in(1));
                a.frndint();
                a.fistp(out(1));
                a.fldcw(in(4));
                a.fld(in(0));
                a.fistp(out(2, 8));
                storeFlags(a, 0);
            }, { 0x000008c5, 0x00000002, 0x00000001, 0x00000000 });
        });

        const TestCase s_MMXWords("MMX word arithmetic leaves i386 results", []
        {
            expect("mmx words", { 0x80007FFF, 0xFFFF0001, 0xFFFF0001, 0x80007FFF }, [](A& a)
            {
                a.movq(x86::mm0, in(0, 8));
                a.movq(x86::mm1, in(2, 8));
                std::int32_t index = 0;
                const auto with = [&](auto operation)
                {
                    a.movq(x86::mm2, x86::mm0);
                    operation();
                    a.movq(out(index, 8), x86::mm2);
                    index += 2;
                };
                with([&]
                {
                    a.paddw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.paddsw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.paddusw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psubsw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psubusw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pmullw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pmulhw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pmulhuw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pmaddwd(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pcmpgtw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pavgw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pmaxsw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pminsw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psubd(x86::mm2, in(2, 8));
                });
                with([&]
                {
                    a.paddq(x86::mm2, x86::mm1);
                });
                a.emms();
            }, { 0x7fff8000, 0x7fff8000, 0x80007fff, 0x80007fff, 0xffff8000, 0xffff8000, 0x80017ffe, 0x7fff8002, 0x00007ffe, 0x7fff0000, 0x80007fff, 0x80007fff, 0x00000000, 0x00000000, 0x7fff0000, 0x7fff0000, 0x0000ffff, 0x0000ffff, 0x0000ffff, 0xffff0000, 0xc0004000, 0xc0004000, 0xffff7fff, 0xffff7fff, 0x80000001, 0x80000001, 0x80017ffe, 0x7ffe8002, 0x7fff8000, 0x7fff8001 });
        });

        const TestCase s_MMXBytes("MMX byte arithmetic, packs, unpacks and shuffles leave i386 results", []
        {
            expect("mmx bytes", { 0x7FFF8001, 0x40302010, 0x80FF0102, 0x01020304 }, [](A& a)
            {
                a.movq(x86::mm0, in(0, 8));
                a.movq(x86::mm1, in(2, 8));
                std::int32_t index = 0;
                const auto with = [&](auto operation)
                {
                    a.movq(x86::mm2, x86::mm0);
                    operation();
                    a.movq(out(index, 8), x86::mm2);
                    index += 2;
                };
                with([&]
                {
                    a.paddb(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.paddusb(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psubusb(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pavgb(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psadbw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pcmpeqb(x86::mm2, x86::mm2);
                });
                with([&]
                {
                    a.punpcklbw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.punpckhwd(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.packuswb(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.packsswb(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.packssdw(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pshufw(x86::mm2, x86::mm1, 0x1B);
                });
                with([&]
                {
                    a.pandn(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.pextrw(x86::eax, x86::mm1, 2);
                    a.pinsrw(x86::mm2, x86::eax, 1);
                    a.pinsrw(x86::mm2, in(2, 2), 3);
                });
                a.pmaxub(x86::mm0, x86::mm1);
                a.movd(out(28), x86::mm0);
                a.movd(x86::eax, x86::mm1);
                a.movd(x86::mm3, x86::eax);
                a.punpckhdq(x86::mm3, x86::mm1);
                a.movq(out(29, 8), x86::mm3);
                a.emms();
            }, { 0xfffe8103, 0x41322314, 0xffff8103, 0x41322314, 0x00007f00, 0x3f2e1d0c, 0x80ff4102, 0x2119120a, 0x00000117, 0x00000000, 0xffffffff, 0xffffffff, 0x01800201, 0x807fffff, 0x03042010, 0x01024030, 0xffffff00, 0xffff00ff, 0x7f7f7f80, 0x7f7f807f, 0x7fff7fff, 0x7fff8000, 0x03040102, 0x010280ff, 0x80000102, 0x01020304, 0x03048001, 0x01022010, 0x80ff8002, 0x00000000, 0x01020304 });
        });

        const TestCase s_MMXShifts("MMX shifts by immediates and by registers, past the lanes' width, leave i386 results", []
        {
            expect("mmx shifts", { 0x80017FFF, 0xF0000001, 33, 0, 64, 0, 3, 0, 0, 1 }, [](A& a)
            {
                a.movq(x86::mm0, in(0, 8));
                std::int32_t index = 0;
                const auto with = [&](auto operation)
                {
                    a.movq(x86::mm2, x86::mm0);
                    operation();
                    a.movq(out(index, 8), x86::mm2);
                    index += 2;
                };
                with([&]
                {
                    a.psllw(x86::mm2, 4);
                });
                with([&]
                {
                    a.psrlw(x86::mm2, 17);
                });
                with([&]
                {
                    a.psraw(x86::mm2, 20);
                });
                with([&]
                {
                    a.psrad(x86::mm2, 31);
                });
                with([&]
                {
                    a.psllq(x86::mm2, 63);
                });
                with([&]
                {
                    a.psrlq(x86::mm2, 4);
                });
                with([&]
                {
                    a.movq(x86::mm1, in(2, 8));
                    a.psrad(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psrlq(x86::mm2, in(4, 8));
                });
                with([&]
                {
                    a.psrld(x86::mm2, in(6, 8));
                });
                with([&]
                {
                    a.pslld(x86::mm2, in(8, 8));
                });
                with([&]
                {
                    a.psllq(x86::mm2, in(6, 8));
                });
                a.emms();
            }, { 0x0010fff0, 0x00000010, 0x00000000, 0x00000000, 0xffff0000, 0xffff0000, 0xffffffff, 0xffffffff, 0x00000000, 0x80000000, 0x180017ff, 0x0f000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x10002fff, 0x1e000000, 0x00000000, 0x00000000, 0x000bfff8, 0x8000000c });
        });

        const TestCase s_X87Arithmetic("x87 arithmetic leaves i386 results in double precision", []
        {
            expect("x87 arithmetic", join({ bits(1.5), bits(-0.25), { bits(3.0f), 7, 0xFFFFFFFD } }), [](A& a)
            {
                a.fld(in(0, 8));
                a.fadd(in(2, 8));
                a.fstp(out(0, 8));
                a.fld(in(0, 8));
                a.fsub(in(4));
                a.fstp(out(2, 8));
                a.fld(in(0, 8));
                a.fsubr(in(4));
                a.fstp(out(4, 8));
                a.fld(in(0, 8));
                a.fmul(in(2, 8));
                a.fstp(out(6, 8));
                a.fld(in(0, 8));
                a.fdivr(in(4));
                a.fstp(out(8, 8));
                a.fld(in(0, 8));
                a.fild(in(5));
                a.fdivp(x86::st1);
                a.fstp(out(10, 8));
                a.fld(in(0, 8));
                a.fiadd(in(6, 2));
                a.fstp(out(12));
                a.fld1();
                a.fldpi();
                a.fsubp(x86::st1);
                a.fstp(out(13, 8));
                a.fld(in(0, 8));
                a.fld(in(2, 8));
                a.fxch(x86::st1);
                a.fsub(x86::st0, x86::st1);
                a.fstp(out(15, 8));
                a.fstp(x86::st0);
                a.fld(in(0, 8));
                a.fchs();
                a.fabs();
                a.fsqrt();
                a.fst(out(17, 8));
                a.fmul(x86::st0, x86::st0);
                a.fisubr(in(5));
                a.fstp(out(19, 8));
                storeStatus(a, 21);
            }, { 0x00000000, 0x3ff40000, 0x00000000, 0xbff80000, 0x00000000, 0x3ff80000, 0x00000000, 0xbfd80000, 0x00000000, 0x40000000, 0xdb6db6db, 0x3fcb6db6, 0xbfc00000, 0x54442d18, 0xc00121fb, 0x00000000, 0x3ffc0000, 0x1409212e, 0x3ff3988e, 0x00000000, 0x40160000, 0x00000000 });
        });

        const TestCase s_X87IntoRegister("x87 arithmetic into ST(i) computes ST(i) op ST(0), reversed the other way round", []
        {
            expect("x87 into register", { bits(6.0f), bits(2.0f) }, [](A& a)
            {
                a.fld(in(0));
                a.fld(in(1));
                a.fsub(x86::st1, x86::st0);
                a.fsubr(x86::st1, x86::st0);
                a.fdiv(x86::st1, x86::st0);
                a.fdivr(x86::st1, x86::st0);
                a.fmul(x86::st1, x86::st0);
                a.fstp(x86::st0);
                a.fstp(out(0));
            }, { bits(-4.0f) });
        });

        const TestCase s_X87Integers("x87 integer stores round as the control word says and give the integer indefinite where they do not fit", []
        {
            expect("x87 integers", join({ bits(2.5), bits(-2.5), bits(1e10), bits(DoubleNaN), { 0x067F, 0x0A7F, 0x0E7F, 0x027F } }), [](A& a)
            {
                const auto store = [&](std::int32_t from, std::int32_t to, std::uint32_t size)
                {
                    a.fld(in(from, 8));
                    a.fistp(out(to, size));
                };
                store(0, 0, 4);
                store(2, 1, 4);
                store(4, 2, 4);
                store(4, 3, 8);
                store(4, 5, 2);
                store(6, 6, 4);
                a.fnstcw(out(7, 2));
                a.fldcw(in(8, 2));
                store(2, 8, 4);
                a.fld(in(0, 8));
                a.frndint();
                a.fstp(out(9, 8));
                a.fldcw(in(9, 2));
                store(0, 11, 4);
                a.fldcw(in(10, 2));
                a.fld(in(2, 8));
                a.fist(out(12));
                a.frndint();
                a.fstp(out(13, 8));
                a.fldcw(in(11, 2));
                a.fild(in(4, 8));
                a.fistp(out(15, 8));
            }, { 0x00000002, 0xfffffffe, 0x80000000, 0x540be400, 0x00000002, 0x00008000, 0x80000000, 0x0000027f, 0xfffffffd, 0x00000000, 0x40000000, 0x00000003, 0xfffffffe, 0x00000000, 0xc0000000, 0x20000000, 0x4202a05f });
        });

        const TestCase s_X87Compares("x87 compares set C0, C2 and C3, and FCOMI EFLAGS, as the i386 does", []
        {
            expect("x87 compares", join({ bits(1.0), bits(2.0), bits(DoubleNaN), { 1 } }), [](A& a)
            {
                const auto status = [&](std::int32_t to)
                {
                    storeStatus(a, to);
                };
                a.fld(in(0, 8));
                a.fcom(in(2, 8));
                status(0);
                a.fcom(in(0, 8));
                status(1);
                a.fcom(in(4, 8));
                status(2);
                a.ficom(in(6));
                status(3);
                a.fld(in(2, 8));
                status(4);
                a.fcomi(x86::st1);
                storeFlags(a, 5);
                a.fucomip(x86::st0);
                storeFlags(a, 6);
                a.ftst();
                status(7);
                a.fxam();
                status(8);
                a.fld(in(4, 8));
                a.fxam();
                status(9);
                a.fucompp();
                status(10);
                a.fld(in(0, 8));
                a.fld(in(2, 8));
                a.mov(x86::eax, 1);
                a.cmp(x86::eax, 2);
                a.fcmovb(x86::st1);
                a.fstp(out(11, 8));
                a.fcmovne(x86::st0);
                a.fcomp(in(4, 8));
                a.fnstsw(x86::ax);
                a.sahf();
                a.setp(x86::byte_ptr(x86::edi, 13 * 4));
                a.fnstsw(x86::ax);
                status(14);
            }, { 0x00003900, 0x00007800, 0x00007d00, 0x00007800, 0x00007000, 0x00000000, 0x00000040, 0x00003800, 0x00003c00, 0x00003100, 0x00004500, 0x00000000, 0x3ff00000, 0x00000001, 0x00004500 });
        });

        // Values a block begins with on the x87, whose other registers it does not know, as
        // BLACK's code has them: computed over where they are, compared and examined there,
        // as the guest's instructions do, which push nothing the guest did not.
        const TestCase s_X87InPlace("x87 values a block begins with are computed, compared and examined where they are", []
        {
            expect("x87 in place", { bits(2.5f), bits(0.5f), bits(3.0f), bits(0.0f), bits(1.0f), bits(3.0f) }, [](A& a)
            {
                const auto block = [&]
                {
                    const asmjit::Label next = a.new_label();
                    a.jmp(next);
                    a.bind(next);
                };
                a.fld(in(0));
                block();
                a.fadd(in(1));
                a.fmul(in(2));
                a.fstp(out(0));
                a.fld(in(0));
                block();
                a.fcomp(in(2));
                a.fnstsw(x86::ax);
                a.and_(x86::eax, 0x4500);
                a.mov(out(1), x86::eax);
                a.fld(in(3));
                block();
                a.fxam();
                a.fnstsw(x86::word_ptr(x86::ebx));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx));
                a.and_(x86::eax, 0x4700);
                a.mov(out(2), x86::eax);
                a.fstp(x86::st0);
                a.fld(in(4));
                a.fld(in(5));
                block();
                a.fscale();
                a.fstp(x86::st1);
                a.fld(x86::st0);
                a.fabs();
                a.fcomp(in(2));
                a.fnstsw(x86::ax);
                a.sahf();
                a.setbe(x86::al);
                a.movzx(x86::eax, x86::al);
                a.mov(out(3), x86::eax);
                a.fstp(out(4));
            }, { 0x41100000, 0x00000100, 0x00004000, 0x00000000, 0x40c00000 });
        });

        const TestCase s_X87StatusTests("x87 status words tested in AH set PF, ZF and SF as the i386 does", []
        {
            // Compilers' compare idiom: FNSTSW AX, then TEST AH and JP or JNE, as BLACK walks a
            // tree with it. In order: less, greater, equal and unordered.
            expect("x87 status tests", { bits(1.0f), bits(2.0f), bits(NaN) }, [](A& a)
            {
                const std::pair<std::int32_t, std::int32_t> pairs[] = { { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 2 } };
                std::int32_t to = 0;
                for (const auto& [key, other] : pairs)
                {
                    a.fld(in(key));
                    a.fld(in(other));
                    a.fld(x86::st1);
                    a.fcomp(x86::st1);
                    a.fnstsw(x86::ax);
                    a.fstp(x86::st0);
                    a.test(x86::ah, 0x41);
                    storeFlags(a, to++);
                    a.fcom(in(other));
                    a.fnstsw(x86::ax);
                    a.test(x86::ah, 5);
                    storeFlags(a, to++);
                    a.fstp(x86::st0);
                }
            }, { 0x00000000, 0x00000000, 0x00000044, 0x00000044, 0x00000000, 0x00000044, 0x00000004, 0x00000004 });
        });

        const TestCase s_X87ControlWord("FLDCW keeps the control word as the x87 reads it back: bit 6 set, bits 13 to 15 clear", []
        {
            expect("control word", { 0x133F, 0xFFFF, 0x0000 }, [](A& a)
            {
                for (std::int32_t i = 0; i < 3; i++)
                {
                    a.fldcw(in(i, 2));
                    a.fnstcw(out(i, 2));
                }
                a.fninit();
            }, { 0x137F, 0x1F7F, 0x0040 });
        });

        const TestCase s_X87Precision("x87 arithmetic rounds to the control word's precision, as the i386 does", []
        {
            // Direct3D leaves the x87 at 24 bits: BLACK's sorted lists compare a priority on the
            // stack with the same one stored as a float, and spin if the two differ.
            expect("x87 precision", join({ bits(3.0), { 0x007F, 0x027F, 0x3B808081, 102, bits(1e30f) }, bits(2.0) }), [](A& a)
            {
                a.fldcw(in(2, 2));
                a.fld1();
                a.fdiv(in(0, 8));
                a.fstp(out(0, 8));
                a.fild(in(5));
                a.fmul(in(4));
                a.fstp(out(2, 8));
                a.fld(in(7, 8));
                a.fsqrt();
                a.fstp(out(4, 8));
                // The exponent keeps its range: no overflow to infinity.
                a.fld(in(6));
                a.fmul(x86::st0, x86::st0);
                a.fstp(out(6, 8));
                a.fldcw(in(3, 2));
                a.fld1();
                a.fdiv(in(0, 8));
                a.fstp(out(8, 8));
            }, { 0x60000000, 0x3FD55555, 0xC0000000, 0x3FD99999, 0x60000000, 0x3FF6A09E, 0xE0000000, 0x4C63E9E4, 0x55555555, 0x3FD55555 });
        });

        const TestCase s_X87Functions("x87 transcendental and scaling instructions leave i386 results", []
        {
            expect("x87 functions", join({ bits(0.5), bits(3.0), bits(-1.75) }), [](A& a)
            {
                const auto result = [&](std::int32_t to)
                {
                    a.fstp(out(to));
                };
                a.fld(in(0, 8));
                a.fsin();
                result(0);
                a.fld(in(0, 8));
                a.fcos();
                result(1);
                a.fld(in(0, 8));
                a.fsincos();
                result(2);
                result(3);
                a.fld(in(0, 8));
                a.fptan();
                result(4);
                result(5);
                a.fld(in(2, 8));
                a.fld(in(0, 8));
                a.fpatan();
                result(6);
                a.fld(in(0, 8));
                a.fld(in(2, 8));
                a.fyl2x();
                result(7);
                a.fld(in(0, 8));
                a.f2xm1();
                result(8);
                a.fld(in(4, 8));
                a.fld(in(2, 8));
                a.fscale();
                result(9);
                a.fstp(x86::st0);
                a.fld(in(2, 8));
                a.fld(in(4, 8));
                a.fprem();
                result(10);
                storeStatus(a, 11);
                a.fstp(x86::st0);
                a.fldl2e();
                a.fldln2();
                a.fmulp(x86::st1);
                result(12);
                a.fldlg2();
                a.fldl2t();
                a.fmulp(x86::st1);
                result(13);
                a.fldz();
                a.fld(in(4, 8));
                a.frndint();
                a.faddp(x86::st1);
                result(14);
            }, { 0x3ef57744, 0x3f60a940, 0x3f60a940, 0x3ef57744, 0x3f800000, 0x3f0bda7b, 0x3fb3ec43, 0x3f4ae00d, 0x3ed413cd, 0x3fc00000, 0xbfe00000, 0x00003800, 0x3f800000, 0x3f800000, 0xc0000000 });
        });

        const TestCase s_X87ShapeAssumed("a function entered with another x87 stack shape than its translation assumed runs as the i386 does, with the flags it was entered with", []
        {
            expect("x87 shape", join({ bits(2.0), bits(3.0) }), [](A& a)
            {
                asmjit::Label function = a.new_label();
                asmjit::Label over = a.new_label();
                a.jmp(over);
                // Reads the carry before it writes a flag, and ST(1).
                a.bind(function);
                a.setc(x86::cl);
                a.fld1();
                a.faddp(x86::st1);
                a.ret();
                a.bind(over);
                a.fldz();
                a.stc();
                a.call(function);
                a.movzx(x86::eax, x86::cl);
                a.mov(out(6), x86::eax);
                a.fstp(out(0, 8));
                // Two deeper: its block, translated where the stack held one, is entered
                // where it holds two.
                a.fld(in(0, 8));
                a.fld(in(2, 8));
                a.stc();
                a.call(function);
                a.movzx(x86::eax, x86::cl);
                a.mov(out(7), x86::eax);
                a.fstp(out(2, 8));
                a.fstp(out(4, 8));
            }, { 0x00000000, 0x3FF00000, 0x00000000, 0x40100000, 0x00000000, 0x40000000, 1, 1 });
        });

        const TestCase s_X87ShapeAssumedFlagsWritten("a function that writes the flags before its x87 code, entered with another x87 stack shape than its translation assumed, runs as the i386 does", []
        {
            expect("x87 shape, flags written", join({ bits(2.0), bits(3.0) }), [](A& a)
            {
                asmjit::Label function = a.new_label();
                asmjit::Label over = a.new_label();
                a.jmp(over);
                // Writes every flag before it reads one, then adds 1 to ST(1).
                a.bind(function);
                a.test(x86::eax, x86::eax);
                a.fld1();
                a.faddp(x86::st1);
                a.ret();
                a.bind(over);
                a.mov(x86::eax, 5);
                a.fldz();
                a.call(function);
                a.setz(x86::cl);
                a.movzx(x86::ecx, x86::cl);
                a.mov(out(6), x86::ecx);
                a.fstp(out(0, 8));
                // Two deeper: its block, translated where the stack held one, is entered
                // where it holds two.
                a.mov(x86::eax, 0);
                a.fld(in(0, 8));
                a.fld(in(2, 8));
                a.call(function);
                a.setz(x86::cl);
                a.movzx(x86::ecx, x86::cl);
                a.mov(out(7), x86::ecx);
                a.fstp(out(2, 8));
                a.fstp(out(4, 8));
            }, { 0x00000000, 0x3FF00000, 0x00000000, 0x40100000, 0x00000000, 0x40000000, 0, 1 });
        });

        const TestCase s_X87ControlAssumed("a function entered with another x87 control word than its translation assumed rounds at the precision that word sets", []
        {
            expect("x87 control", join({ bits(1.0), bits(3.0) }), [](A& a)
            {
                asmjit::Label function = a.new_label();
                asmjit::Label over = a.new_label();
                a.jmp(over);
                // A third, rounded at the control word's precision.
                a.bind(function);
                a.fld(in(0, 8));
                a.fdiv(in(2, 8));
                a.ret();
                a.bind(over);
                a.call(function);
                a.fstp(out(0, 8));
                // Single precision: its block, translated at double, is entered where the
                // control word sets single.
                a.push(0x007F);
                a.fldcw(x86::word_ptr(x86::esp));
                a.call(function);
                a.fstp(out(2, 8));
                a.mov(x86::dword_ptr(x86::esp), 0x027F);
                a.fldcw(x86::word_ptr(x86::esp));
                a.add(x86::esp, 4);
            }, { 0x55555555, 0x3FD55555, 0x60000000, 0x3FD55555 });
        });

        const TestCase s_X87RoundingAssumed("frndint in a function translated at each control word's rounding rounds as that word says", []
        {
            expect("x87 rounding assumed", join({ bits(2.5), bits(-2.5) }), [](A& a)
            {
                constexpr std::uint32_t Words[] = { 0x027F, 0x067F, 0x0A7F, 0x0E7F };
                asmjit::Label over = a.new_label();
                std::vector<asmjit::Label> functions;
                a.jmp(over);
                // One function for each word, first entered at it: 2.5 and -2.5 rounded.
                for (std::size_t i = 0; i < std::size(Words); i++)
                {
                    functions.push_back(a.new_label());
                    a.bind(functions.back());
                    a.fld(in(0, 8));
                    a.frndint();
                    a.fld(in(2, 8));
                    a.frndint();
                    a.ret();
                }
                a.bind(over);
                a.push(0x027F);
                for (std::size_t i = 0; i < std::size(Words); i++)
                {
                    a.mov(x86::dword_ptr(x86::esp), Words[i]);
                    a.fldcw(x86::word_ptr(x86::esp));
                    a.call(functions[i]);
                    a.fstp(out(static_cast<std::int32_t>(i * 4), 8));
                    a.fstp(out(static_cast<std::int32_t>(i * 4 + 2), 8));
                }
                a.mov(x86::dword_ptr(x86::esp), 0x027F);
                a.fldcw(x86::word_ptr(x86::esp));
                a.add(x86::esp, 4);
            }, { 0, 0xC0000000, 0, 0x40000000, 0, 0xC0080000, 0, 0x40000000, 0, 0xC0000000, 0, 0x40080000, 0, 0xC0000000, 0, 0x40000000 });
        });

        const TestCase s_X87ShapeReturned("a function that returns a float on the x87 stack returns it where the code after its call goes on, the flags it set read or not", []
        {
            expect("x87 shape returned", join({ bits(2.0), bits(3.0) }), [](A& a)
            {
                asmjit::Label function = a.new_label();
                asmjit::Label over = a.new_label();
                a.jmp(over);
                // Returns in ST(0), with the carry set.
                a.bind(function);
                a.fld(in(0, 8));
                a.stc();
                a.ret();
                a.bind(over);
                a.fld(in(2, 8));
                a.clc();
                // The carry read after the return first.
                a.call(function);
                a.setc(x86::al);
                a.movzx(x86::eax, x86::al);
                a.mov(out(6), x86::eax);
                a.fstp(out(0, 8));
                // The flags written after the return first.
                a.call(function);
                a.xor_(x86::eax, x86::eax);
                a.fstp(out(2, 8));
                a.fstp(out(4, 8));
            }, { 0x00000000, 0x40000000, 0x00000000, 0x40000000, 0x00000000, 0x40080000, 1 });
        });

        const TestCase s_X87Memory("x87 extended loads and stores, and FNSTENV, FNSAVE and FRSTOR, keep the i386's formats", []
        {
            expect("x87 memory", join({ { 0, 0xC0000000, 0x3FFF }, bits(0.1), bits(-3.0) }), [](A& a)
            {
                a.fld(in(0, 10));
                a.fstp(out(0, 8));
                a.fld(in(3, 8));
                a.fstp(out(2, 10));
                a.fld(in(5, 8));
                a.fld1();
                // The control and status words, but the exception flags; the rest is the
                // processor's.
                a.fnstenv(x86::ptr(x86::ebx, 0x80, 28));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx, 0x80));
                a.mov(out(5), x86::eax);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx, 0x84));
                a.and_(x86::eax, 0x7F00);
                a.mov(out(6), x86::eax);
                a.fnsave(x86::ptr(x86::ebx, 0, 108));
                storeStatus(a, 7);
                a.frstor(x86::ptr(x86::ebx, 0, 108));
                a.fstp(out(8, 8));
                a.fstp(out(10, 8));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx, 0));
                a.mov(out(12), x86::eax);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx, 4));
                a.and_(x86::eax, 0x7F00);
                a.mov(out(13), x86::eax);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx, 36));
                a.mov(out(14), x86::eax);
            }, { 0x00000000, 0x3ff80000, 0xccccd000, 0xcccccccc, 0x00003ffb, 0x0000027f, 0x00003000, 0x00000000, 0x00000000, 0x3ff00000, 0x00000000, 0xc0080000, 0x0000027f, 0x00003000, 0x00003fff });
        });
    }
}
