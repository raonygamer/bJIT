#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>
#include <bjit/guest/Memory.hpp>

#include <asmjit/x86.h>

#include <bit>
#include <cstdint>
#include <functional>
#include <limits>
#include <print>
#include <string>
#include <string_view>
#include <vector>

/// SSE, MMX and x87 instructions, case by case: each runs as a program of its own, which reads
/// its inputs through ESI and writes its results through EDI, and the results are compared
/// with what an i386 leaves. On x86-64 hosts the instructions run as they are, on others as
/// the translation implements them, the x87 one in double precision, as the guest's control
/// word, double precision, asks.
namespace bjit::tests
{
    namespace
    {
        namespace x86 = asmjit::x86;
        /// The assembler the cases write their programs with.
        using A = x86::Assembler;

        /// Where the cases' inputs are, in ESI: .data, past what the image puts there.
        constexpr guest::Address Inputs = SyntheticXBE::DataAddress + 0x100;
        /// Where the cases' results are, in EDI: 32 dwords, zeroed before each case.
        constexpr guest::Address Results = Inputs + 0x80;
        /// Scratch memory for the cases, in EBX.
        constexpr guest::Address Scratch = Inputs + 0x100;

        /// A float as the dword that holds it.
        ///
        /// @param value The float.
        /// @return Its bits.
        std::uint32_t Bits(float value)
        {
            return std::bit_cast<std::uint32_t>(value);
        }

        /// A double as two dwords, low first.
        ///
        /// @param value The double.
        /// @return Its bits.
        std::vector<std::uint32_t> Bits(double value)
        {
            const auto all = std::bit_cast<std::uint64_t>(value);
            return { static_cast<std::uint32_t>(all), static_cast<std::uint32_t>(all >> 32) };
        }

        /// Puts lists of dwords one after the other, for inputs and results that mix sizes.
        ///
        /// @param parts The lists, in order.
        /// @return Their dwords.
        std::vector<std::uint32_t> Join(std::initializer_list<std::vector<std::uint32_t>> parts)
        {
            std::vector<std::uint32_t> all;
            for (const std::vector<std::uint32_t>& part : parts)
            {
                all.insert(all.end(), part.begin(), part.end());
            }
            return all;
        }

        /// Addresses an input.
        ///
        /// @param index The input's index, in dwords from Inputs.
        /// @param size The operand's size in bytes.
        /// @return The operand.
        x86::Mem In(std::int32_t index, std::uint32_t size = 4)
        {
            return x86::ptr(x86::esi, index * 4, size);
        }

        /// Addresses a result.
        ///
        /// @param index The result's index, in dwords from Results.
        /// @param size The operand's size in bytes.
        /// @return The operand.
        x86::Mem Out(std::int32_t index, std::uint32_t size = 4)
        {
            return x86::ptr(x86::edi, index * 4, size);
        }

        /// Stores EFLAGS' CF, PF, ZF, SF and OF at Out(index). Uses EAX.
        ///
        /// @param a The case's assembler.
        /// @param index The result's index.
        void StoreFlags(A& a, std::int32_t index)
        {
            a.pushfd();
            a.pop(x86::eax);
            a.and_(x86::eax, 0x8C5);
            a.mov(Out(index), x86::eax);
        }

        /// Stores the x87 status word's C0 to C3 and TOP at Out(index): the exception flags
        /// are not kept. Uses EAX.
        ///
        /// @param a The case's assembler.
        /// @param index The result's index.
        void StoreStatus(A& a, std::int32_t index)
        {
            a.fnstsw(x86::ax);
            a.and_(x86::eax, 0x7F00);
            a.mov(Out(index), x86::eax);
        }

        /// Sets CF, PF, ZF, SF and OF, and AF.
        ///
        /// @param a The case's assembler.
        void SetFlags(A& a)
        {
            a.push(0x8D7);
            a.popfd();
        }

        /// Runs a case as a program of its own and checks its results, printing them where
        /// they differ, with an asterisk on each that does.
        ///
        /// @param name The case's name, printed with its results.
        /// @param inputs The dwords at Inputs.
        /// @param code Writes the case's instructions, which read Inputs through ESI and
        ///             write Results through EDI.
        /// @param expected The dwords the results should be, from Results; where empty, the
        ///                 case fails and prints the first 32, to find them.
        void Expect(std::string_view name, const std::vector<std::uint32_t>& inputs, const std::function<void(A&)>& code, const std::vector<std::uint32_t>& expected)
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

            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(bytes)).value()));
            for (std::size_t i = 0; i < inputs.size(); i++)
            {
                guest::Store<std::uint32_t>(Inputs + static_cast<guest::Address>(i * 4), inputs[i]);
            }
            for (std::size_t i = 0; i < 32; i++)
            {
                guest::Store<std::uint32_t>(Results + static_cast<guest::Address>(i * 4), 0);
            }
            const auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            if (!stop || stop->Reason != guest::StopReason::ThreadExit)
            {
                std::println(stderr, "{}: stopped at {:#x}", name, stop ? stop->Registers.EIP : 0);
                return;
            }
            std::vector<std::uint32_t> results;
            for (std::size_t i = 0; i < expected.size() || (expected.empty() && i < 32); i++)
            {
                results.push_back(guest::Load<std::uint32_t>(Results + static_cast<guest::Address>(i * 4)));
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

        const float NaN = std::numeric_limits<float>::quiet_NaN();         ///< A quiet single-precision NaN.
        const double DoubleNaN = std::numeric_limits<double>::quiet_NaN(); ///< A quiet double-precision NaN.

        const TestCase ScalarSingle("SSE scalar arithmetic leaves i386 results and keeps the upper lanes", []
        {
            Expect("scalar", { Bits(1.5f), Bits(-2.25f), Bits(3.0f), Bits(0.1f) }, [](A& a)
            {
                a.movss(x86::xmm0, In(0));
                a.movss(x86::xmm1, In(1));
                a.movaps(x86::xmm2, x86::xmm0);
                a.addss(x86::xmm2, x86::xmm1);
                a.movss(Out(0), x86::xmm2);
                a.movaps(x86::xmm2, x86::xmm0);
                a.subss(x86::xmm2, In(2));
                a.movss(Out(1), x86::xmm2);
                a.movaps(x86::xmm2, x86::xmm1);
                a.mulss(x86::xmm2, In(3));
                a.movss(Out(2), x86::xmm2);
                a.movaps(x86::xmm2, x86::xmm0);
                a.divss(x86::xmm2, In(3));
                a.movss(Out(3), x86::xmm2);
                a.sqrtss(x86::xmm2, In(2));
                a.movss(Out(4), x86::xmm2);
                a.movups(x86::xmm3, In(0, 16));
                a.movss(x86::xmm3, x86::xmm1);
                a.movups(Out(5, 16), x86::xmm3);
                a.movups(x86::xmm3, In(0, 16));
                a.movss(x86::xmm3, In(2));
                a.movups(Out(9, 16), x86::xmm3);
            }, { 0xbf400000, 0xbfc00000, 0xbe666667, 0x41700000, 0x3fddb3d7, 0xc0100000, 0xc0100000, 0x40400000, 0x3dcccccd, 0x40400000, 0x00000000, 0x00000000, 0x00000000 });
        });

        const TestCase ScalarChain("A scalar chain merges the final value with the original upper lanes", []
        {
            Expect("a rotation between additions preserves the upper lanes", { Bits(1.f), Bits(2.f), Bits(4.f), Bits(8.f) }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movaps(x86::xmm1, x86::xmm0);
                a.shufps(x86::xmm1, x86::xmm0, 0x39);
                a.addss(x86::xmm0, x86::xmm1);
                a.movaps(x86::xmm2, x86::xmm1);
                a.shufps(x86::xmm2, x86::xmm1, 0x39);
                a.addss(x86::xmm0, x86::xmm2);
                a.movaps(x86::xmm3, x86::xmm0);
                a.addss(x86::xmm0, x86::xmm1);
                a.movups(Out(0, 16), x86::xmm3);
                a.movups(Out(4, 16), x86::xmm0);
                a.movups(Out(8, 16), x86::xmm2);
            }, { Bits(7.f), Bits(2.f), Bits(4.f), Bits(8.f), Bits(9.f), Bits(2.f), Bits(4.f), Bits(8.f), Bits(4.f), Bits(8.f), Bits(1.f), Bits(2.f) });
            Expect("scalar chain", { Bits(2.f), 1, 2, 3 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movss(x86::xmm1, In(0));
                a.cvtsi2ss(x86::xmm0, In(3));
                a.mulss(x86::xmm0, x86::xmm0);
                a.subss(x86::xmm0, x86::xmm1);
                a.addss(x86::xmm0, x86::xmm0);
                a.movups(Out(0, 16), x86::xmm0);
                a.divss(x86::xmm0, x86::xmm1);
                a.addss(x86::xmm0, In(0));
                a.sqrtss(x86::xmm0, x86::xmm0);
                a.movups(Out(4, 16), x86::xmm0);
            }, { Bits(14.f), 1, 2, 3, Bits(3.f), 1, 2, 3 });
        });

        const TestCase ScalarUpperLanes("Scalar operations respect changes between zero and packed upper lanes", []
        {
            Expect("scalar upper lanes", { Bits(2.0f), 2, 3, 4 }, [](A& a)
            {
                a.movss(x86::xmm0, In(0));
                a.movaps(x86::xmm1, x86::xmm0);
                a.mulss(x86::xmm1, x86::xmm0);
                a.addss(x86::xmm1, x86::xmm0);
                a.movups(Out(0, 16), x86::xmm1);
                a.movups(x86::xmm1, In(0, 16));
                a.addss(x86::xmm1, x86::xmm0);
                a.movups(Out(4, 16), x86::xmm1);
                a.movaps(x86::xmm0, x86::xmm1);
                a.mulss(x86::xmm0, x86::xmm1);
                a.movups(Out(8, 16), x86::xmm0);
                a.xorps(x86::xmm1, x86::xmm1);
                a.cvtsi2ss(x86::xmm1, In(2));
                a.subss(x86::xmm1, In(0));
                a.movups(Out(12, 16), x86::xmm1);
            }, { Bits(6.f), 0, 0, 0, Bits(4.f), 2, 3, 4, Bits(16.f), 2, 3, 4, Bits(1.f), 0, 0, 0 });
        });

        // An x87 result stored as a single and read back by SSE arithmetic in one block: the
        // lowering keeps the read memory where its x87 conversion keeps the operation off the vector
        // path.
        const TestCase ScalarAfterX87("SSE scalar arithmetic reads memory an x87 store just wrote", []
        {
            Expect("scalar after x87", { Bits(0.5f), Bits(0.866f), Bits(1.5707964f) }, [](A& a)
            {
                a.fld(In(0));
                a.fld(In(1));
                a.fpatan();
                a.fstp(x86::dword_ptr(x86::ebx));
                a.movss(x86::xmm0, In(2));
                a.subss(x86::xmm0, x86::dword_ptr(x86::ebx));
                a.movss(Out(1), x86::xmm0);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.mov(Out(0), x86::eax);
            }, { 0x3f060b67, 0x3f860a28 });
            // Singles the x87 rounded, which the passes forward from the stores to SSE's
            // operands: FSTP's rounding, then MULSS and COMISS on it.
            Expect("mulss and comiss after x87", { Bits(-2.5f), Bits(1.5f) }, [](A& a)
            {
                a.fld(In(0));
                a.fabs();
                a.fstp(x86::dword_ptr(x86::ebx));
                a.fld(In(1));
                a.fabs();
                a.fstp(x86::dword_ptr(x86::ebx, 4));
                a.movss(x86::xmm0, x86::dword_ptr(x86::ebx));
                a.mulss(x86::xmm0, x86::dword_ptr(x86::ebx, 4));
                a.movss(Out(0), x86::xmm0);
                a.movss(x86::xmm1, x86::dword_ptr(x86::ebx));
                a.comiss(x86::xmm1, x86::dword_ptr(x86::ebx, 4));
                a.seta(x86::al);
                a.movzx(x86::eax, x86::al);
                a.mov(Out(1), x86::eax);
            }, { 0x40700000, 1 });
            // The control word FSTCW saved, read after FLDCW changed it, as the MSVC runtime's
            // _controlfp does: the passes forward the read to the word as it was.
            Expect("fstcw; fldcw; movsx", { 0x027F }, [](A& a)
            {
                a.fldcw(x86::word_ptr(x86::esi));
                a.fstcw(x86::word_ptr(x86::ebx));
                a.mov(x86::ax, x86::word_ptr(x86::ebx));
                a.or_(x86::ax, 0x0C00);
                a.mov(x86::word_ptr(x86::ebx, 4), x86::ax);
                a.fldcw(x86::word_ptr(x86::ebx, 4));
                a.movsx(x86::eax, x86::word_ptr(x86::ebx));
                a.mov(Out(0), x86::eax);
                a.fstcw(x86::word_ptr(x86::ebx, 8));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx, 8));
                a.mov(Out(1), x86::eax);
                a.fldcw(x86::word_ptr(x86::ebx));
            }, { 0x027F, 0x0E7F });
        });

        const TestCase PackedSingle("SSE packed arithmetic and shuffles leave i386 results", []
        {
            Expect("packed", { Bits(1.0f), Bits(2.0f), Bits(3.0f), Bits(4.0f), Bits(10.0f), Bits(20.0f), Bits(30.0f), Bits(40.0f) }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                const auto with = [&](std::int32_t index, auto operation)
                {
                    a.movaps(x86::xmm2, x86::xmm0);
                    operation();
                    a.movups(Out(index, 16), x86::xmm2);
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
                    a.mulps(x86::xmm2, In(4, 16));
                });
                a.shufps(x86::xmm0, x86::xmm0, 0x93);
                a.movups(Out(28, 16), x86::xmm0);
            }, { 0x41300000, 0x41b00000, 0x42040000, 0x42300000, 0x40800000, 0x40400000, 0x41a00000, 0x41200000, 0x3f800000, 0x41200000, 0x40000000, 0x41a00000, 0x40400000, 0x41f00000, 0x40800000, 0x42200000, 0x41f00000, 0x42200000, 0x40400000, 0x40800000, 0x3f800000, 0x40000000, 0x41200000, 0x41a00000, 0xc2b40000, 0xc3340000, 0xc3870000, 0xc3b40000, 0x40800000, 0x3f800000, 0x40000000, 0x40400000 });
        });

        /// A two-source SHUFPS still takes its upper lanes from the second source.
        const TestCase ShuffleSources("SHUFPS broadcasts, rotations and mixed sources preserve lane order", []
        {
            Expect("shuffle sources", { 1, 2, 3, 4, 5, 6, 7, 8 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                a.shufps(x86::xmm0, x86::xmm0, 0x39);
                a.movups(Out(0, 16), x86::xmm0);
                a.shufps(x86::xmm0, x86::xmm1, 0x55);
                a.movups(Out(4, 16), x86::xmm0);
                a.shufps(x86::xmm1, x86::xmm1, 0xAA);
                a.movups(Out(8, 16), x86::xmm1);
            }, { 2, 3, 4, 1, 3, 3, 6, 6, 7, 7, 7, 7 });
        });

        const TestCase ShufflePairs("Mixed SHUFPS rotations and middle pairs select the correct source", []
        {
            Expect("scalar store sees the copy before the rotation", { 1, 2, 3, 4 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.xorps(x86::xmm1, x86::xmm1);
                a.movaps(x86::xmm1, x86::xmm0);
                a.movss(Out(0), x86::xmm1);
                a.shufps(x86::xmm1, x86::xmm0, 0x39);
                a.movups(Out(1, 16), x86::xmm1);
            }, { 1, 2, 3, 4, 1 });
            Expect("mixed lane pairs", { 1, 2, 3, 4, 5, 6, 7, 8 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                a.shufps(x86::xmm0, x86::xmm1, 0x39);
                a.movups(Out(0, 16), x86::xmm0);
                a.shufps(x86::xmm0, In(4, 16), 0x94);
                a.movups(Out(4, 16), x86::xmm0);
                a.unpckhps(x86::xmm1, x86::xmm0);
                a.shufps(x86::xmm0, x86::xmm1, 0x94);
                a.movups(Out(8, 16), x86::xmm0);
                a.movups(Out(12, 16), x86::xmm1);
            }, { 2, 3, 8, 5, 2, 3, 6, 7, 2, 3, 6, 8, 7, 6, 8, 7 });
        });

        const TestCase ShuffleMasks("All SHUFPS lane orders work from a copied or aliased source", []
        {
            for (int base = 0; base < 256; base += 8)
            {
                std::vector<std::uint32_t> expected;
                for (int mask = base; mask < base + 8; ++mask)
                    for (int shift = 0; shift < 8; shift += 2)
                        expected.push_back(1 + ((mask >> shift) & 3));
                Expect("shuffle masks", { 1, 2, 3, 4 }, [base](A& a)
                {
                    a.movups(x86::xmm0, In(0, 16));
                    for (int i = 0; i < 8; ++i)
                    {
                        a.movaps(x86::xmm1, x86::xmm0);
                        a.shufps(x86::xmm1, x86::xmm0, base + i);
                        a.movups(Out(i * 4, 16), x86::xmm1);
                    }
                }, expected);
            }
            Expect("alternating XYZ rotations", { 1, 2, 3, 4, 5, 6, 7, 8 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                a.shufps(x86::xmm0, x86::xmm0, 0xC9);
                a.shufps(x86::xmm1, x86::xmm1, 0xD2);
                a.movaps(x86::xmm2, x86::xmm0);
                a.shufps(x86::xmm2, x86::xmm0, 0xC9);
                a.movaps(x86::xmm3, x86::xmm1);
                a.shufps(x86::xmm3, x86::xmm1, 0xD2);
                a.movups(Out(0, 16), x86::xmm0);
                a.movups(Out(4, 16), x86::xmm1);
                a.movups(Out(8, 16), x86::xmm2);
                a.movups(Out(12, 16), x86::xmm3);
            }, { 2, 3, 1, 4, 7, 5, 6, 8, 3, 1, 2, 4, 6, 7, 5, 8 });
            Expect("rotation copy destination is still in use", { 1, 2, 3, 4, 5, 6, 7, 8 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                a.shufps(x86::xmm0, x86::xmm0, 0xC9);
                a.movaps(x86::xmm2, x86::xmm1);
                a.movaps(x86::xmm1, x86::xmm0);
                a.shufps(x86::xmm1, x86::xmm0, 0xC9);
                a.rcpps(x86::xmm3, x86::xmm2);
                a.shufps(x86::xmm0, x86::xmm0, 0xC9);
                a.movups(Out(0, 16), x86::xmm0);
                a.movups(Out(4, 16), x86::xmm1);
                a.movups(Out(8, 16), x86::xmm2);
            }, { 3, 1, 2, 4, 3, 1, 2, 4, 5, 6, 7, 8 });
            Expect("interleaved shuffle copies", { 1, 2, 3, 4, 5, 6, 7, 8 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movaps(x86::xmm1, x86::xmm0);
                a.movaps(x86::xmm2, x86::xmm0);
                a.shufps(x86::xmm1, x86::xmm0, 0x42);
                a.shufps(x86::xmm2, x86::xmm0, 0x09);
                a.movups(Out(0, 16), x86::xmm1);
                a.movups(Out(4, 16), x86::xmm2);
                a.movups(x86::xmm3, In(4, 16));
                a.movaps(x86::xmm1, x86::xmm0);
                a.movaps(x86::xmm0, x86::xmm3);
                a.shufps(x86::xmm1, x86::xmm0, 0x39);
                a.movups(Out(8, 16), x86::xmm1);
                a.shufps(x86::xmm0, x86::xmm0, 0xD2);
                a.movups(Out(12, 16), x86::xmm0);
            }, { 3, 1, 1, 2, 2, 3, 1, 1, 2, 3, 8, 5, 7, 5, 6, 8 });
        });

        const TestCase ScalarOperands("Scalar spills feed integer bit copies and single-lane arithmetic", []
        {
            Expect("scalar stack operands", { Bits(9.f), 2, 3, 4, 0x80000000, Bits(16.f) }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movss(x86::xmm1, In(4));
                a.movss(x86::xmm2, In(5));
                a.sub(x86::esp, 8);
                a.movss(x86::dword_ptr(x86::esp), x86::xmm1);
                a.mov(x86::eax, x86::dword_ptr(x86::esp));
                a.mov(Out(4), x86::eax);
                a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm0);
                a.sqrtss(x86::xmm0, x86::dword_ptr(x86::esp, 4));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm2);
                a.addss(x86::xmm0, x86::dword_ptr(x86::esp, 4));
                a.movups(Out(0, 16), x86::xmm0);
                a.add(x86::esp, 8);
            }, { Bits(12.f), 2, 3, 4, 0x80000000 });
        });

        const TestCase IntegerSpills("MOVSS and MOVD read stack spills as bits and clear upper lanes", []
        {
            Expect("integer to vector through stack", { 0xFFC01234, 0x80000000, 3, 4 }, [](A& a)
            {
                a.mov(x86::eax, In(0));
                a.mov(x86::edx, In(1));
                a.movups(x86::xmm0, In(0, 16));
                a.sub(x86::esp, 8);
                a.mov(x86::dword_ptr(x86::esp, 4), x86::eax);
                a.movss(x86::xmm0, x86::dword_ptr(x86::esp, 4));
                a.movups(Out(0, 16), x86::xmm0);
                a.mov(x86::dword_ptr(x86::esp), x86::edx);
                a.movss(x86::xmm0, x86::dword_ptr(x86::esp));
                a.shufps(x86::xmm0, x86::xmm0, 0);
                a.movups(Out(4, 16), x86::xmm0);
                a.movq(x86::mm0, In(0, 8));
                a.mov(x86::dword_ptr(x86::esp), x86::eax);
                a.movd(x86::mm0, x86::dword_ptr(x86::esp));
                a.movq(Out(8, 8), x86::mm0);
                a.emms();
                a.add(x86::esp, 8);
            }, { 0xFFC01234, 0, 0, 0, 0x80000000, 0x80000000, 0x80000000, 0x80000000, 0xFFC01234, 0 });
        });

        const TestCase ScalarStores("Adjacent scalar stores retain address order and forward the last lane", []
        {
            Expect("an intervening scalar load can replace the source lane", { Bits(-3.f), Bits(5.f) }, [](A& a)
            {
                a.sub(x86::esp, 4);
                a.movss(x86::xmm0, In(0));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.fld(x86::dword_ptr(x86::esp));
                a.fabs();
                a.fstp(x86::dword_ptr(x86::esp));
                a.movss(x86::xmm0, In(1));
                a.subss(x86::xmm0, x86::dword_ptr(x86::esp));
                a.movss(Out(0), x86::xmm0);
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.movss(x86::xmm0, In(1));
                a.subss(x86::xmm0, x86::dword_ptr(x86::esp));
                a.movss(Out(1), x86::xmm0);
                a.add(x86::esp, 4);
            }, { Bits(2.f), Bits(3.f) });
            Expect("stack store pairs", { 1, 2, 3 }, [](A& a)
            {
                a.movss(x86::xmm0, In(0));
                a.movss(x86::xmm1, In(1));
                a.movss(x86::xmm2, In(2));
                a.sub(x86::esp, 16);
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm0);
                a.movss(x86::dword_ptr(x86::esp, 12), x86::xmm1);
                a.movss(x86::dword_ptr(x86::esp, 8), x86::xmm2);
                a.movss(x86::xmm3, x86::dword_ptr(x86::esp, 8));
                a.movss(Out(4), x86::xmm3);
                for (int i = 0; i < 4; ++i)
                {
                    a.mov(x86::eax, x86::dword_ptr(x86::esp, i * 4));
                    a.mov(Out(i), x86::eax);
                }
                a.add(x86::esp, 16);
            }, { 1, 1, 3, 2, 3 });
        });

        const TestCase SignMasks("MOVMSKPS and PMOVMSKB preserve lane order and ignore payload bits", []
        {
            for (unsigned lane = 0; lane < 16; ++lane)
            {
                std::vector<std::uint32_t> input(4, 0x7f7f7f7fu);
                input[lane / 4] |= 0x80u << ((lane % 4) * 8);
                const auto bytes = 1u << lane;
                const auto words = lane % 4 == 3 ? 1u << (lane / 4) : 0u;
                Expect("one sign bit", input, [](A& a)
                {
                    a.movups(x86::xmm0, In(0, 16));
                    a.movmskps(x86::eax, x86::xmm0);
                    a.mov(Out(0), x86::eax);
                    a.pmovmskb(x86::eax, x86::xmm0);
                    a.mov(Out(1), x86::eax);
                    a.movq(x86::mm0, In(0, 8));
                    a.pmovmskb(x86::eax, x86::mm0);
                    a.mov(Out(2), x86::eax);
                    a.emms();
                }, { words, bytes, bytes & 255 });
            }
        });

        const TestCase LogicCompare("SSE logic, MIN, MAX, CMP and MOVMSKPS leave i386 results, NaN as the i386 takes it", []
        {
            Expect("logic", { Bits(1.0f), Bits(-0.0f), Bits(NaN), Bits(5.0f), Bits(2.0f), Bits(0.0f), Bits(3.0f), Bits(NaN) }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                const auto with = [&](std::int32_t index, auto operation)
                {
                    a.movaps(x86::xmm2, x86::xmm0);
                    operation();
                    a.movups(Out(index, 16), x86::xmm2);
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
                    a.minss(x86::xmm2, In(6));
                    a.maxss(x86::xmm2, x86::xmm1);
                    a.cmpss(x86::xmm2, In(4), 2);
                });
                a.movmskps(x86::eax, x86::xmm0);
                a.mov(Out(28), x86::eax);
                a.xorps(x86::xmm0, x86::xmm1);
                a.orps(x86::xmm0, x86::xmm1);
                a.andps(x86::xmm0, In(0, 16));
                a.movlps(Out(29, 8), x86::xmm0);
            }, { 0x3f800000, 0x00000000, 0x40400000, 0x7fc00000, 0x40000000, 0x00000000, 0x40400000, 0x7fc00000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x40000000, 0x00000000, 0x00000000, 0x3f400000, 0xffffffff, 0x80000000, 0x7fc00000, 0x40a00000, 0x00000002, 0x3f800000, 0x80000000 });
        });

        const TestCase RoundingModes("MXCSR rounding and flush-to-zero remain independent", []
        {
            Expect("rounding directions", { 0x1f80, 0x3f80, 0x5f80, 0x7f80, 0x9f80, Bits(1.5f), Bits(-1.5f), 0x00800000, Bits(0.5f) }, [](A& a)
            {
                for (int i = 0; i < 5; ++i)
                {
                    a.ldmxcsr(In(i));
                    a.cvtss2si(x86::eax, In(5));
                    a.mov(Out(i * 3), x86::eax);
                    a.cvtss2si(x86::eax, In(6));
                    a.mov(Out(i * 3 + 1), x86::eax);
                    a.movss(x86::xmm0, In(7));
                    a.mulss(x86::xmm0, In(8));
                    a.movss(Out(i * 3 + 2), x86::xmm0);
                }
                a.ldmxcsr(In(0));
            }, { 2, 0xfffffffe, 0x00400000, 1, 0xfffffffe, 0x00400000, 2, 0xffffffff, 0x00400000, 1, 0xffffffff, 0x00400000, 2, 0xfffffffe, 0 });
        });

        const TestCase Conversions("SSE conversions round as MXCSR says and give the integer indefinite where they do not fit", []
        {
            Expect("conversions", { Bits(1.5f), Bits(-2.5f), Bits(3e9f), Bits(NaN), Bits(2.5f), Bits(-1e10f), 7, 0xFFFFFFFD, 0x3F80, 0x1F80 }, [](A& a)
            {
                const auto truncate = [&](std::int32_t from, std::int32_t to)
                {
                    a.cvttss2si(x86::eax, In(from));
                    a.mov(Out(to), x86::eax);
                };
                const auto round = [&](std::int32_t from, std::int32_t to)
                {
                    a.cvtss2si(x86::eax, In(from));
                    a.mov(Out(to), x86::eax);
                };
                truncate(0, 0);
                truncate(1, 1);
                truncate(2, 2);
                truncate(3, 3);
                round(4, 4);
                round(1, 5);
                round(5, 6);
                // But its exception flags, which are not kept.
                a.stmxcsr(Out(7));
                a.and_(Out(7), 0xFFC0);
                a.ldmxcsr(In(8));
                round(0, 8);
                a.cvtsi2ss(x86::xmm0, In(6));
                a.movss(Out(9), x86::xmm0);
                a.ldmxcsr(In(9));
                a.movq(x86::mm0, In(6, 8));
                a.cvtpi2ps(x86::xmm1, x86::mm0);
                a.movlps(Out(10, 8), x86::xmm1);
                a.cvtps2pi(x86::mm1, In(0, 8));
                a.movq(Out(12, 8), x86::mm1);
                a.cvttps2pi(x86::mm2, In(2, 8));
                a.movq(Out(14, 8), x86::mm2);
                a.mov(x86::ecx, -5);
                a.cvtsi2ss(x86::xmm2, x86::ecx);
                a.movss(Out(16), x86::xmm2);
                a.emms();
            }, { 0x00000001, 0xfffffffe, 0x80000000, 0x80000000, 0x00000002, 0xfffffffe, 0x80000000, 0x00001f80, 0x00000001, 0x40e00000, 0x40e00000, 0xc0400000, 0x00000002, 0xfffffffe, 0x80000000, 0x80000000, 0xc0a00000 });
        });

        /// Signed upper bounds are exactly representable in the source formats.
        const TestCase ConversionBounds("Scalar and packed conversions reject positive overflow and unordered inputs", []
        {
            Expect("signed dword limits", { Bits(0x1.fffffep30f), Bits(0x1p31f), Bits(-0x1p32f), Bits(-NaN) }, [](A& a)
            {
                a.cvttps2pi(x86::mm0, In(0, 8));
                a.movq(Out(0, 8), x86::mm0);
                a.cvtps2pi(x86::mm1, In(2, 8));
                a.movq(Out(2, 8), x86::mm1);
                a.emms();
                for (int i = 0; i < 4; ++i)
                {
                    a.cvttss2si(x86::eax, In(i));
                    a.mov(Out(4 + i), x86::eax);
                }
            }, { 0x7FFFFF80, 0x80000000, 0x80000000, 0x80000000, 0x7FFFFF80, 0x80000000, 0x80000000, 0x80000000 });
            Expect("signed qword limits", Join({ Bits(0x1p63), Bits(0x1.fffffffffffffp62), Bits(-0x1p64), Bits(DoubleNaN) }), [](A& a)
            {
                for (int i = 0; i < 8; i += 2)
                {
                    a.fld(In(i, 8));
                    a.fistp(Out(i, 8));
                }
            }, { 0, 0x80000000, 0xFFFFFC00, 0x7FFFFFFF, 0, 0x80000000, 0, 0x80000000 });
        });

        const TestCase FloatParity("LAHF and FNSTSW parity branches distinguish ordered and unordered comparisons", []
        {
            enum class Source
            {
                SSE,
                Status,
                Pop
            };
            for (const auto source : { Source::SSE, Source::Status, Source::Pop })
            {
                for (const unsigned mask : { 0x44u, 0x05u, 0x41u })
                {
                    for (const bool odd : { false, true })
                    {
                        std::vector<std::uint32_t> expected;
                        for (const auto status : { 1u, 0x40u, 0u, 0x45u })
                        {
                            const auto bits = status & mask;
                            const bool one = bits && bits != mask;
                            expected.push_back(one == odd);
                            expected.push_back(status | (source == Source::Status ? 0 : 2));
                            expected.push_back((one ? 0 : 4) | (bits ? 0 : 0x40));
                        }
                        Expect("floating parity", { Bits(-1.f), Bits(0.f), Bits(1.f), Bits(NaN) }, [=](A& a)
                        {
                            for (int i = 0; i < 4; ++i)
                            {
                                const auto taken = a.new_label();
                                a.mov(x86::edx, 1);
                                if (source == Source::SSE)
                                {
                                    a.movss(x86::xmm0, In(i));
                                    a.ucomiss(x86::xmm0, In(1));
                                    a.lahf();
                                }
                                else if (source == Source::Pop)
                                {
                                    a.fld(In(1));
                                    a.fld(In(i));
                                    a.fucomip(x86::st1);
                                    a.fstp(x86::st0);
                                    a.lahf();
                                }
                                else
                                {
                                    a.fld(In(i));
                                    a.fcomp(In(1));
                                    a.fnstsw(x86::ax);
                                }
                                a.test(x86::ah, mask);
                                odd ? a.jnp(taken) : a.jp(taken);
                                a.mov(x86::edx, 0);
                                a.bind(taken);
                                a.mov(Out(3 * i), x86::edx);
                                a.movzx(x86::edx, x86::ah);
                                a.mov(Out(3 * i + 1), x86::edx);
                                StoreFlags(a, 3 * i + 2);
                            }
                        }, expected);
                    }
                }
            }
        });

        const TestCase StatusZero("Zero branches on the x87 status retain the tested byte flags", []
        {
            for (const auto mask : { 1u, 0x41u })
            {
                std::vector<std::uint32_t> expected;
                for (const auto bits : { 1u, 0x40u, 0u, 0x45u })
                {
                    const auto value = bits & mask;
                    expected.push_back(!value);
                    expected.push_back(value == 0x41 ? 4 : value ? 0
                                                                 : 0x44);
                }
                Expect("test status", { Bits(-1.f), Bits(0.f), Bits(1.f), Bits(NaN) }, [=](A& a)
                {
                    for (int i = 0; i < 4; ++i)
                    {
                        const auto taken = a.new_label();
                        a.mov(x86::edx, 1);
                        a.fld(In(i));
                        a.fcomp(In(1));
                        a.fnstsw(x86::ax);
                        a.test(x86::ah, mask);
                        a.jz(taken);
                        a.mov(x86::edx, 0);
                        a.bind(taken);
                        a.mov(Out(2 * i), x86::edx);
                        StoreFlags(a, 2 * i + 1);
                    }
                }, expected);
            }
        });

        const TestCase CompareBranches("Floating branches preserve flags on shared exits and live fallthroughs", []
        {
            Expect("floating branch after a discarded register", { Bits(-1.f), Bits(0.f), Bits(1.f), Bits(NaN) }, [](A& a)
            {
                for (int i = 0; i < 4; ++i)
                {
                    const auto taken = a.new_label();
                    a.mov(x86::edx, 1);
                    a.fld(In(1));
                    a.fld(In(i));
                    a.fucomip(x86::st1);
                    a.fstp(x86::st0);
                    a.jbe(taken);
                    a.mov(x86::edx, 0);
                    a.bind(taken);
                    a.mov(Out(i * 2), x86::edx);
                    StoreFlags(a, i * 2 + 1);
                }
            }, { 1, 1, 1, 0x40, 0, 0, 1, 0x45 });
            Expect("scheduled floating guards", { Bits(1.f), Bits(2.f), Bits(NaN) }, [](A& a)
            {
                const auto check = [&](int left, int to)
                {
                    const auto end = a.new_label();
                    a.movss(x86::xmm0, In(left));
                    a.ucomiss(x86::xmm0, In(0));
                    a.movaps(x86::xmm1, x86::xmm0);
                    a.movss(x86::xmm0, In(1));
                    a.jp(end);
                    a.comiss(x86::xmm1, x86::xmm0);
                    a.mov(x86::eax, 0);
                    a.jb(end);
                    a.comiss(x86::xmm1, In(1));
                    a.movss(x86::xmm1, In(2));
                    a.jbe(end);
                    a.mov(x86::eax, 1);
                    a.bind(end);
                    StoreFlags(a, to);
                };
                check(0, 0);
                check(1, 1);
                check(2, 2);
            }, { 1, 0x40, 0x45 });
            Expect("comiss branches", { Bits(1.f), Bits(2.f), Bits(NaN) }, [](A& a)
            {
                const auto check = [&](int left, int right, int to)
                {
                    const auto end = a.new_label();
                    a.movss(x86::xmm0, In(left));
                    a.comiss(x86::xmm0, In(right));
                    a.jb(end);
                    a.ucomiss(x86::xmm0, In(0));
                    a.jbe(end);
                    a.comiss(x86::xmm0, In(2));
                    a.jnp(end);
                    a.comiss(x86::xmm0, In(0));
                    a.jnb(end);
                    // No overwrite on this fallthrough.
                    a.mov(x86::eax, 0);
                    a.bind(end);
                    StoreFlags(a, to);
                };
                check(0, 1, 0);
                check(2, 1, 1);
                check(0, 0, 2);
                check(1, 0, 3);
            }, { 1, 0x45, 0x40, 0 });
        });

        const TestCase CompareFlags("COMISS and UCOMISS set ZF, PF and CF as the i386 does, and clear OF and SF", []
        {
            Expect("comiss", { Bits(1.0f), Bits(2.0f), Bits(NaN) }, [](A& a)
            {
                const auto compare = [&](std::int32_t lhs, std::int32_t rhs, std::int32_t to, bool unordered)
                {
                    a.movss(x86::xmm0, In(lhs));
                    SetFlags(a);
                    unordered ? a.ucomiss(x86::xmm0, In(rhs)) : a.comiss(x86::xmm0, In(rhs));
                    StoreFlags(a, to);
                };
                compare(0, 1, 0, false);
                compare(1, 0, 1, false);
                compare(0, 0, 2, true);
                compare(0, 2, 3, true);
                compare(2, 2, 4, false);
            }, { 0x00000001, 0x00000000, 0x00000040, 0x00000045, 0x00000045 });
        });

        const TestCase KeptFlags("SSE, MMX and x87 instructions that leave EFLAGS keep them", []
        {
            Expect("kept flags", { Bits(1.5f), Bits(NaN), 3, 0, 0x0E7F }, [](A& a)
            {
                SetFlags(a);
                a.movss(x86::xmm0, In(0));
                a.minss(x86::xmm0, In(1));
                a.cmpss(x86::xmm0, In(1), 0);
                a.cvttss2si(x86::eax, In(1));
                a.cvtss2si(x86::eax, In(0));
                a.cvtps2pi(x86::mm0, In(0, 8));
                a.psraw(x86::mm0, In(2, 8));
                // MMX leaves the x87 registers full on the i386.
                a.emms();
                a.fld(In(0));
                a.fcom(In(1));
                a.frndint();
                a.fistp(Out(1));
                a.fldcw(In(4));
                a.fld(In(0));
                a.fistp(Out(2, 8));
                StoreFlags(a, 0);
            }, { 0x000008c5, 0x00000002, 0x00000001, 0x00000000 });
        });

        const TestCase MMXWords("MMX word arithmetic leaves i386 results", []
        {
            Expect("mmx words", { 0x80007FFF, 0xFFFF0001, 0xFFFF0001, 0x80007FFF }, [](A& a)
            {
                a.movq(x86::mm0, In(0, 8));
                a.movq(x86::mm1, In(2, 8));
                std::int32_t index = 0;
                const auto with = [&](auto operation)
                {
                    a.movq(x86::mm2, x86::mm0);
                    operation();
                    a.movq(Out(index, 8), x86::mm2);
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
                    a.psubd(x86::mm2, In(2, 8));
                });
                with([&]
                {
                    a.paddq(x86::mm2, x86::mm1);
                });
                a.emms();
            }, { 0x7fff8000, 0x7fff8000, 0x80007fff, 0x80007fff, 0xffff8000, 0xffff8000, 0x80017ffe, 0x7fff8002, 0x00007ffe, 0x7fff0000, 0x80007fff, 0x80007fff, 0x00000000, 0x00000000, 0x7fff0000, 0x7fff0000, 0x0000ffff, 0x0000ffff, 0x0000ffff, 0xffff0000, 0xc0004000, 0xc0004000, 0xffff7fff, 0xffff7fff, 0x80000001, 0x80000001, 0x80017ffe, 0x7ffe8002, 0x7fff8000, 0x7fff8001 });
        });

        const TestCase MMXBytes("MMX byte arithmetic, packs, unpacks and shuffles leave i386 results", []
        {
            Expect("mmx bytes", { 0x7FFF8001, 0x40302010, 0x80FF0102, 0x01020304 }, [](A& a)
            {
                a.movq(x86::mm0, In(0, 8));
                a.movq(x86::mm1, In(2, 8));
                std::int32_t index = 0;
                const auto with = [&](auto operation)
                {
                    a.movq(x86::mm2, x86::mm0);
                    operation();
                    a.movq(Out(index, 8), x86::mm2);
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
                    a.pinsrw(x86::mm2, In(2, 2), 3);
                });
                a.pmaxub(x86::mm0, x86::mm1);
                a.movd(Out(28), x86::mm0);
                a.movd(x86::eax, x86::mm1);
                a.movd(x86::mm3, x86::eax);
                a.punpckhdq(x86::mm3, x86::mm1);
                a.movq(Out(29, 8), x86::mm3);
                a.emms();
            }, { 0xfffe8103, 0x41322314, 0xffff8103, 0x41322314, 0x00007f00, 0x3f2e1d0c, 0x80ff4102, 0x2119120a, 0x00000117, 0x00000000, 0xffffffff, 0xffffffff, 0x01800201, 0x807fffff, 0x03042010, 0x01024030, 0xffffff00, 0xffff00ff, 0x7f7f7f80, 0x7f7f807f, 0x7fff7fff, 0x7fff8000, 0x03040102, 0x010280ff, 0x80000102, 0x01020304, 0x03048001, 0x01022010, 0x80ff8002, 0x00000000, 0x01020304 });
        });

        const TestCase PackedMaximum("MMX signed maximum preserves both outputs and checks both stack operands", []
        {
            Expect("masked selection", { 5, 7, 4, 0xffffffff, 9, 10 }, [](A& a)
            {
                a.sub(x86::esp, 24);
                a.movq(x86::mm0, In(0, 8));
                a.movq(x86::qword_ptr(x86::esp), x86::mm0);
                a.movups(x86::xmm0, In(2, 16));
                a.movups(x86::ptr(x86::esp, 8), x86::xmm0);
                const auto select = [&](int lhs, int copy, int rhs, int other, int out)
                {
                    a.movd(x86::mm0, x86::dword_ptr(x86::esp, lhs));
                    a.movd(x86::mm1, x86::dword_ptr(x86::esp, copy));
                    a.pcmpgtd(x86::mm0, x86::qword_ptr(x86::esp, rhs));
                    a.pand(x86::mm1, x86::mm0);
                    a.pandn(x86::mm0, x86::qword_ptr(x86::esp, other));
                    a.por(x86::mm0, x86::mm1);
                    a.movq(Out(out, 8), x86::mm0);
                    a.movq(Out(out + 2, 8), x86::mm1);
                };
                select(0, 0, 8, 8, 0);
                select(0, 0, 16, 16, 4);
                select(0, 4, 8, 8, 8);
                select(0, 0, 16, 8, 12);
                a.emms();
                a.add(x86::esp, 24);
            }, { 5, 0, 5, 0, 9, 10, 0, 0, 7, 0, 7, 0, 4, 0xffffffff, 0, 0 });
        });

        const TestCase LaneTransfers("Partial vector memory transfers preserve the other lane or zero it for MOVD", []
        {
            Expect("lane transfers", { 1, 2, 3, 4, 5, 6, 7, 8 }, [](A& a)
            {
                a.movups(x86::xmm0, In(0, 16));
                a.movups(x86::xmm1, In(4, 16));
                a.sub(x86::esp, 8);
                a.movhps(x86::qword_ptr(x86::esp), x86::xmm0);
                a.movlps(x86::xmm1, x86::qword_ptr(x86::esp));
                a.movlps(x86::qword_ptr(x86::esp), x86::xmm0);
                a.movhps(x86::xmm0, x86::qword_ptr(x86::esp));
                a.movd(x86::mm0, x86::dword_ptr(x86::esp, 4));
                a.movq(Out(8, 8), x86::mm0);
                a.movd(x86::dword_ptr(x86::esp), x86::mm0);
                a.emms();
                a.mov(x86::eax, x86::dword_ptr(x86::esp));
                a.mov(Out(10), x86::eax);
                a.add(x86::esp, 8);
                a.movups(Out(0, 16), x86::xmm1);
                a.movups(Out(4, 16), x86::xmm0);
            }, { 3, 4, 7, 8, 1, 2, 1, 2, 2, 0, 2 });
        });

        const TestCase MMXShifts("MMX shifts by immediates and by registers, past the lanes' width, leave i386 results", []
        {
            Expect("mmx shifts", { 0x80017FFF, 0xF0000001, 33, 0, 64, 0, 3, 0, 0, 1 }, [](A& a)
            {
                a.movq(x86::mm0, In(0, 8));
                std::int32_t index = 0;
                const auto with = [&](auto operation)
                {
                    a.movq(x86::mm2, x86::mm0);
                    operation();
                    a.movq(Out(index, 8), x86::mm2);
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
                    a.movq(x86::mm1, In(2, 8));
                    a.psrad(x86::mm2, x86::mm1);
                });
                with([&]
                {
                    a.psrlq(x86::mm2, In(4, 8));
                });
                with([&]
                {
                    a.psrld(x86::mm2, In(6, 8));
                });
                with([&]
                {
                    a.pslld(x86::mm2, In(8, 8));
                });
                with([&]
                {
                    a.psllq(x86::mm2, In(6, 8));
                });
                a.emms();
            }, { 0x0010fff0, 0x00000010, 0x00000000, 0x00000000, 0xffff0000, 0xffff0000, 0xffffffff, 0xffffffff, 0x00000000, 0x80000000, 0x180017ff, 0x0f000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x10002fff, 0x1e000000, 0x00000000, 0x00000000, 0x000bfff8, 0x8000000c });
        });

        const TestCase X87Arithmetic("x87 arithmetic leaves i386 results in double precision", []
        {
            Expect("x87 arithmetic", Join({ Bits(1.5), Bits(-0.25), { Bits(3.0f), 7, 0xFFFFFFFD } }), [](A& a)
            {
                a.fld(In(0, 8));
                a.fadd(In(2, 8));
                a.fstp(Out(0, 8));
                a.fld(In(0, 8));
                a.fsub(In(4));
                a.fstp(Out(2, 8));
                a.fld(In(0, 8));
                a.fsubr(In(4));
                a.fstp(Out(4, 8));
                a.fld(In(0, 8));
                a.fmul(In(2, 8));
                a.fstp(Out(6, 8));
                a.fld(In(0, 8));
                a.fdivr(In(4));
                a.fstp(Out(8, 8));
                a.fld(In(0, 8));
                a.fild(In(5));
                a.fdivp(x86::st1);
                a.fstp(Out(10, 8));
                a.fld(In(0, 8));
                a.fiadd(In(6, 2));
                a.fstp(Out(12));
                a.fld1();
                a.fldpi();
                a.fsubp(x86::st1);
                a.fstp(Out(13, 8));
                a.fld(In(0, 8));
                a.fld(In(2, 8));
                a.fxch(x86::st1);
                a.fsub(x86::st0, x86::st1);
                a.fstp(Out(15, 8));
                a.fstp(x86::st0);
                a.fld(In(0, 8));
                a.fchs();
                a.fabs();
                a.fsqrt();
                a.fst(Out(17, 8));
                a.fmul(x86::st0, x86::st0);
                a.fisubr(In(5));
                a.fstp(Out(19, 8));
                StoreStatus(a, 21);
            }, { 0x00000000, 0x3ff40000, 0x00000000, 0xbff80000, 0x00000000, 0x3ff80000, 0x00000000, 0xbfd80000, 0x00000000, 0x40000000, 0xdb6db6db, 0x3fcb6db6, 0xbfc00000, 0x54442d18, 0xc00121fb, 0x00000000, 0x3ffc0000, 0x1409212e, 0x3ff3988e, 0x00000000, 0x40160000, 0x00000000 });
        });

        const TestCase X87IntoRegister("x87 arithmetic into ST(i) computes ST(i) op ST(0), reversed the other way round", []
        {
            Expect("x87 into register", { Bits(6.0f), Bits(2.0f) }, [](A& a)
            {
                a.fld(In(0));
                a.fld(In(1));
                a.fsub(x86::st1, x86::st0);
                a.fsubr(x86::st1, x86::st0);
                a.fdiv(x86::st1, x86::st0);
                a.fdivr(x86::st1, x86::st0);
                a.fmul(x86::st1, x86::st0);
                a.fstp(x86::st0);
                a.fstp(Out(0));
            }, { Bits(-4.0f) });
        });

        const TestCase X87SignCorrection("A conditional add keeps the signed input, flags and older floating values", []
        {
            for (const auto input : { 3u, 0xfffffffdu })
            {
                Expect("conditional floating add", { input, Bits(0.5f) }, [](A& a)
                {
                    const auto done = a.new_label();
                    a.fld1();
                    a.mov(x86::eax, In(0));
                    a.test(x86::eax, x86::eax);
                    a.push(x86::eax);
                    a.fild(x86::dword_ptr(x86::esp));
                    a.movzx(x86::eax, x86::al);
                    a.jge(done);
                    a.fadd(In(1));
                    a.bind(done);
                    a.faddp(x86::st1);
                    a.fstp(Out(0, 8));
                    a.sets(Out(2, 1));
                    a.pop(x86::eax);
                }, Join({ Bits(input == 3 ? 4.0 : -1.5), { input >> 31 } }));
            }
        });

        const TestCase X87StackIntegers("x87 integer loads convert the signed value of the exact stack slot", []
        {
            Expect("push and spill before fild", { 0x80000001, 0x7FFFFFFF }, [](A& a)
            {
                a.mov(x86::eax, In(0));
                a.mov(x86::edx, In(1));
                a.push(x86::eax);
                a.fild(x86::dword_ptr(x86::esp));
                a.fstp(Out(0, 8));
                a.push(x86::eax);
                a.mov(x86::dword_ptr(x86::esp, 4), x86::edx);
                a.fild(x86::dword_ptr(x86::esp, 4));
                a.fstp(Out(2, 8));
                a.mov(x86::dword_ptr(x86::esp), x86::eax);
                a.fild(x86::dword_ptr(x86::esp, 4));
                a.fstp(Out(4, 8));
                a.pop(x86::eax);
                a.pop(x86::edx);
                a.mov(Out(6), x86::eax);
                a.mov(Out(7), x86::edx);
            }, Join({ Bits(-2147483647.0), Bits(2147483647.0), Bits(2147483647.0), { 0x80000001, 0x7FFFFFFF } }));
        });

        const TestCase X87Integers("x87 integer stores round as the control word says and give the integer indefinite where they do not fit", []
        {
            Expect("x87 integers", Join({ Bits(2.5), Bits(-2.5), Bits(1e10), Bits(DoubleNaN), { 0x067F, 0x0A7F, 0x0E7F, 0x027F } }), [](A& a)
            {
                const auto store = [&](std::int32_t from, std::int32_t to, std::uint32_t size)
                {
                    a.fld(In(from, 8));
                    a.fistp(Out(to, size));
                };
                store(0, 0, 4);
                store(2, 1, 4);
                store(4, 2, 4);
                store(4, 3, 8);
                store(4, 5, 2);
                store(6, 6, 4);
                a.fnstcw(Out(7, 2));
                a.fldcw(In(8, 2));
                store(2, 8, 4);
                a.fld(In(0, 8));
                a.frndint();
                a.fstp(Out(9, 8));
                a.fldcw(In(9, 2));
                store(0, 11, 4);
                a.fldcw(In(10, 2));
                a.fld(In(2, 8));
                a.fist(Out(12));
                a.frndint();
                a.fstp(Out(13, 8));
                a.fldcw(In(11, 2));
                a.fild(In(4, 8));
                a.fistp(Out(15, 8));
            }, { 0x00000002, 0xfffffffe, 0x80000000, 0x540be400, 0x00000002, 0x00008000, 0x80000000, 0x0000027f, 0xfffffffd, 0x00000000, 0x40000000, 0x00000003, 0xfffffffe, 0x00000000, 0xc0000000, 0x20000000, 0x4202a05f });
        });

        const TestCase X87Compares("x87 compares set C0, C2 and C3, and FCOMI EFLAGS, as the i386 does", []
        {
            Expect("x87 compares", Join({ Bits(1.0), Bits(2.0), Bits(DoubleNaN), { 1 } }), [](A& a)
            {
                const auto status = [&](std::int32_t to)
                {
                    StoreStatus(a, to);
                };
                a.fld(In(0, 8));
                a.fcom(In(2, 8));
                status(0);
                a.fcom(In(0, 8));
                status(1);
                a.fcom(In(4, 8));
                status(2);
                a.ficom(In(6));
                status(3);
                a.fld(In(2, 8));
                status(4);
                a.fcomi(x86::st1);
                StoreFlags(a, 5);
                a.fucomip(x86::st0);
                StoreFlags(a, 6);
                a.ftst();
                status(7);
                a.fxam();
                status(8);
                a.fld(In(4, 8));
                a.fxam();
                status(9);
                a.fucompp();
                status(10);
                a.fld(In(0, 8));
                a.fld(In(2, 8));
                a.mov(x86::eax, 1);
                a.cmp(x86::eax, 2);
                a.fcmovb(x86::st1);
                a.fstp(Out(11, 8));
                a.fcmovne(x86::st0);
                a.fcomp(In(4, 8));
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
        const TestCase X87InPlace("x87 values a block begins with are computed, compared and examined where they are", []
        {
            Expect("x87 in place", { Bits(2.5f), Bits(0.5f), Bits(3.0f), Bits(0.0f), Bits(1.0f), Bits(3.0f) }, [](A& a)
            {
                const auto block = [&]
                {
                    const asmjit::Label next = a.new_label();
                    a.jmp(next);
                    a.bind(next);
                };
                a.fld(In(0));
                block();
                a.fadd(In(1));
                a.fmul(In(2));
                a.fstp(Out(0));
                a.fld(In(0));
                block();
                a.fcomp(In(2));
                a.fnstsw(x86::ax);
                a.and_(x86::eax, 0x4500);
                a.mov(Out(1), x86::eax);
                a.fld(In(3));
                block();
                a.fxam();
                a.fnstsw(x86::word_ptr(x86::ebx));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx));
                a.and_(x86::eax, 0x4700);
                a.mov(Out(2), x86::eax);
                a.fstp(x86::st0);
                a.fld(In(4));
                a.fld(In(5));
                block();
                a.fscale();
                a.fstp(x86::st1);
                a.fld(x86::st0);
                a.fabs();
                a.fcomp(In(2));
                a.fnstsw(x86::ax);
                a.sahf();
                a.setbe(x86::al);
                a.movzx(x86::eax, x86::al);
                a.mov(Out(3), x86::eax);
                a.fstp(Out(4));
            }, { 0x41100000, 0x00000100, 0x00004000, 0x00000000, 0x40c00000 });
        });

        const TestCase X87StatusTests("x87 status words tested in AH set PF, ZF and SF as the i386 does", []
        {
            // Compilers' compare idiom: FNSTSW AX, then TEST AH and JP or JNE, as BLACK walks a
            // tree with it. In order: less, greater, equal and unordered.
            Expect("x87 status tests", { Bits(1.0f), Bits(2.0f), Bits(NaN) }, [](A& a)
            {
                const std::pair<std::int32_t, std::int32_t> pairs[] = { { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 2 } };
                std::int32_t to = 0;
                for (const auto& [key, other] : pairs)
                {
                    a.fld(In(key));
                    a.fld(In(other));
                    a.fld(x86::st1);
                    a.fcomp(x86::st1);
                    a.fnstsw(x86::ax);
                    a.fstp(x86::st0);
                    a.test(x86::ah, 0x41);
                    StoreFlags(a, to++);
                    a.fcom(In(other));
                    a.fnstsw(x86::ax);
                    a.test(x86::ah, 5);
                    StoreFlags(a, to++);
                    a.fstp(x86::st0);
                }
            }, { 0x00000000, 0x00000000, 0x00000044, 0x00000044, 0x00000000, 0x00000044, 0x00000004, 0x00000004 });
        });

        const TestCase X87Depth("deferred x87 TOP wraps without changing C3 or the control word", []
        {
            Expect("x87 TOP", { 0x027f }, [](A& a)
            {
                a.fldcw(In(0, 2));
                a.fldz();
                a.ftst();
                StoreStatus(a, 0);
                for (int i = 0; i < 4; ++i)
                    a.fld1();
                StoreStatus(a, 1);
                for (int i = 0; i < 3; ++i)
                    a.fld1();
                StoreStatus(a, 2);
                for (int i = 0; i < 3; ++i)
                    a.fstp(x86::st0);
                StoreStatus(a, 3);
                for (int i = 0; i < 4; ++i)
                    a.fstp(x86::st0);
                StoreStatus(a, 4);
                a.fstp(x86::st0);
                StoreStatus(a, 5);
                a.fnstcw(Out(6, 2));
            }, { 0x7800, 0x5800, 0x4000, 0x5800, 0x7800, 0x4000, 0x027f });
        });

        const TestCase X87ControlWord("FLDCW keeps the control word as the x87 reads it back: bit 6 set, bits 13 to 15 clear", []
        {
            Expect("control word", { 0x133F, 0xFFFF, 0x0000 }, [](A& a)
            {
                for (std::int32_t i = 0; i < 3; i++)
                {
                    a.fldcw(In(i, 2));
                    a.fnstcw(Out(i, 2));
                }
                a.fninit();
            }, { 0x137F, 0x1F7F, 0x0040 });
        });

        const TestCase ScalarClamp("scalar clamps respect overwritten inputs, signed zeros and NaNs", []
        {
            Expect("clobbered limit", { Bits(2.f), Bits(5.f), Bits(-0.f), Bits(NaN) }, [](A& a)
            {
                a.sub(x86::esp, 8);
                a.movss(x86::xmm0, In(0));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.movss(x86::xmm0, In(1));
                a.minss(x86::xmm0, x86::dword_ptr(x86::esp));
                a.movups(Out(0, 16), x86::xmm0);
                a.movups(x86::xmm1, In(0, 16));
                a.movss(x86::xmm0, In(2));
                a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm0);
                a.xorps(x86::xmm2, x86::xmm2);
                a.movss(x86::xmm1, x86::xmm2);
                a.maxss(x86::xmm1, x86::dword_ptr(x86::esp, 4));
                a.movups(Out(4, 16), x86::xmm1);
                a.movss(x86::xmm2, In(3));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm2);
                a.minss(x86::xmm0, x86::dword_ptr(x86::esp));
                a.movss(Out(8), x86::xmm0);
                a.maxss(x86::xmm0, In(1));
                a.movss(Out(9), x86::xmm0);
                a.add(x86::esp, 8);
            }, { Bits(2.f), 0, 0, 0, Bits(-0.f), Bits(5.f), Bits(-0.f), Bits(NaN), Bits(NaN), Bits(5.f) });
        });

        const TestCase StackLanes("partial overwrites rebuild each lane from the correct source", []
        {
            for (unsigned mask = 1; mask < 16; ++mask)
            {
                std::vector<std::uint32_t> expected = { 1, 2, 3, 4 };
                for (unsigned lane = 0; lane < 4; ++lane)
                    if (mask & (1u << lane))
                        expected[lane] += 4;
                Expect("stack lanes " + std::to_string(mask), { 1, 2, 3, 4, 5, 6, 7, 8 }, [mask](A& a)
                {
                    a.sub(x86::esp, 24);
                    a.movups(x86::xmm0, In(0, 16));
                    a.movups(x86::ptr(x86::esp, 4), x86::xmm0);
                    for (unsigned lane = 0; lane < 4; ++lane)
                    {
                        if (mask & (1u << lane))
                        {
                            a.movss(x86::xmm0, In(4 + lane));
                            a.movss(x86::dword_ptr(x86::esp, 4 + lane * 4), x86::xmm0);
                        }
                    }
                    a.movups(x86::xmm0, x86::ptr(x86::esp, 4));
                    a.movups(Out(0, 16), x86::xmm0);
                    a.add(x86::esp, 24);
                }, expected);
            }
        });

        const TestCase ScalarPointers("scalar reloads through pointers keep the slot and all four lanes", []
        {
            Expect("stack pointers", { Bits(2.f), Bits(3.f) }, [](A& a)
            {
                a.push(In(0));
                a.push(In(1));
                a.movss(x86::xmm0, In(1));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.lea(x86::edx, x86::ptr(x86::esp));
                a.movss(x86::xmm1, x86::dword_ptr(x86::edx));
                a.shufps(x86::xmm1, x86::xmm1, 0);
                a.addss(x86::xmm1, x86::xmm0);
                a.movups(Out(0, 16), x86::xmm1);
                a.lea(x86::eax, x86::ptr(x86::esp, 4));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.movss(x86::xmm1, x86::dword_ptr(x86::eax, -4));
                a.movups(Out(4, 16), x86::xmm1);
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.lea(x86::edx, x86::ptr(x86::esp, 4));
                a.movss(x86::xmm1, x86::dword_ptr(x86::edx));
                a.shufps(x86::xmm1, x86::xmm1, 0);
                a.movups(Out(8, 16), x86::xmm1);
                a.pop(Out(12));
                a.pop(Out(13));
            }, { Bits(6.f), Bits(3.f), Bits(3.f), Bits(3.f), Bits(3.f), 0, 0, 0, Bits(2.f), Bits(2.f), Bits(2.f), Bits(2.f), Bits(3.f), Bits(2.f) });
        });

        const TestCase SignificandTies("Single-precision x87 arithmetic rounds either sign to even and preserves special values", []
        {
            const auto halfway = 1.0 + 0x1p-24;
            const auto odd = 1.0 + 3 * 0x1p-24;
            const auto rounded = 1.0 + 0x1p-22;
            const auto inf = std::numeric_limits<double>::infinity();
            const auto nan = std::bit_cast<double>(std::uint64_t{ 0x7ff8000012345678 });
            Expect("24-bit ties", Join({ { 0x007f, 0x027f, Bits(1.f) }, Bits(halfway), Bits(odd), Bits(-halfway), Bits(-odd), Bits(0.0), Bits(-0.0), Bits(inf), Bits(-inf), Bits(nan) }), [](A& a)
            {
                a.fldcw(In(0, 2));
                for (int i = 0; i < 9; ++i)
                {
                    a.fld(In(3 + 2 * i, 8));
                    a.fmul(In(2));
                    a.fstp(Out(2 * i, 8));
                }
                a.fldcw(In(1, 2));
            }, Join({ Bits(1.0), Bits(rounded), Bits(-1.0), Bits(-rounded), Bits(0.0), Bits(-0.0), Bits(inf), Bits(-inf), Bits(nan) }));
        });

        const TestCase X87Precision("x87 arithmetic rounds to the control word's precision, as the i386 does", []
        {
            // Direct3D leaves the x87 at 24 bits: BLACK's sorted lists compare a priority on the
            // stack with the same one stored as a float, and spin if the two differ.
            Expect("x87 precision", Join({ Bits(3.0), { 0x007F, 0x027F, 0x3B808081, 102, Bits(1e30f) }, Bits(2.0) }), [](A& a)
            {
                a.fldcw(In(2, 2));
                a.fld1();
                a.fdiv(In(0, 8));
                a.fstp(Out(0, 8));
                a.fild(In(5));
                a.fmul(In(4));
                a.fstp(Out(2, 8));
                a.fld(In(7, 8));
                a.fsqrt();
                a.fstp(Out(4, 8));
                // The exponent keeps its range: no overflow to infinity.
                a.fld(In(6));
                a.fmul(x86::st0, x86::st0);
                a.fstp(Out(6, 8));
                a.fldcw(In(3, 2));
                a.fld1();
                a.fdiv(In(0, 8));
                a.fstp(Out(8, 8));
            }, { 0x60000000, 0x3FD55555, 0xC0000000, 0x3FD99999, 0x60000000, 0x3FF6A09E, 0xE0000000, 0x4C63E9E4, 0x55555555, 0x3FD55555 });
        });

        const TestCase X87Functions("x87 transcendental and scaling instructions leave i386 results", []
        {
            Expect("x87 functions", Join({ Bits(0.5), Bits(3.0), Bits(-1.75) }), [](A& a)
            {
                const auto result = [&](std::int32_t to)
                {
                    a.fstp(Out(to));
                };
                a.fld(In(0, 8));
                a.fsin();
                result(0);
                a.fld(In(0, 8));
                a.fcos();
                result(1);
                a.fld(In(0, 8));
                a.fsincos();
                result(2);
                result(3);
                a.fld(In(0, 8));
                a.fptan();
                result(4);
                result(5);
                a.fld(In(2, 8));
                a.fld(In(0, 8));
                a.fpatan();
                result(6);
                a.fld(In(0, 8));
                a.fld(In(2, 8));
                a.fyl2x();
                result(7);
                a.fld(In(0, 8));
                a.f2xm1();
                result(8);
                a.fld(In(4, 8));
                a.fld(In(2, 8));
                a.fscale();
                result(9);
                a.fstp(x86::st0);
                a.fld(In(2, 8));
                a.fld(In(4, 8));
                a.fprem();
                result(10);
                StoreStatus(a, 11);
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
                a.fld(In(4, 8));
                a.frndint();
                a.faddp(x86::st1);
                result(14);
            }, { 0x3ef57744, 0x3f60a940, 0x3f60a940, 0x3ef57744, 0x3f800000, 0x3f0bda7b, 0x3fb3ec43, 0x3f4ae00d, 0x3ed413cd, 0x3fc00000, 0xbfe00000, 0x00003800, 0x3f800000, 0x3f800000, 0xc0000000 });
        });

        const TestCase X87Memory("x87 extended loads and stores, and FNSTENV, FNSAVE and FRSTOR, keep the i386's formats", []
        {
            Expect("x87 memory", Join({ { 0, 0xC0000000, 0x3FFF }, Bits(0.1), Bits(-3.0) }), [](A& a)
            {
                a.fld(In(0, 10));
                a.fstp(Out(0, 8));
                a.fld(In(3, 8));
                a.fstp(Out(2, 10));
                a.fld(In(5, 8));
                a.fld1();
                // The control and status words, but the exception flags; the rest is the
                // processor's.
                a.fnstenv(x86::ptr(x86::ebx, 0x80, 28));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx, 0x80));
                a.mov(Out(5), x86::eax);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx, 0x84));
                a.and_(x86::eax, 0x7F00);
                a.mov(Out(6), x86::eax);
                a.fnsave(x86::ptr(x86::ebx, 0, 108));
                StoreStatus(a, 7);
                a.frstor(x86::ptr(x86::ebx, 0, 108));
                a.fstp(Out(8, 8));
                a.fstp(Out(10, 8));
                a.movzx(x86::eax, x86::word_ptr(x86::ebx, 0));
                a.mov(Out(12), x86::eax);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx, 4));
                a.and_(x86::eax, 0x7F00);
                a.mov(Out(13), x86::eax);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx, 36));
                a.mov(Out(14), x86::eax);
            }, { 0x00000000, 0x3ff80000, 0xccccd000, 0xcccccccc, 0x00003ffb, 0x0000027f, 0x00003000, 0x00000000, 0x00000000, 0x3ff00000, 0x00000000, 0xc0080000, 0x0000027f, 0x00003000, 0x00003fff });
        });
    }
}
