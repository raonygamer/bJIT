#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>
#include <bjit/guest/Memory.hpp>

#include <asmjit/x86.h>

#include <cstdint>
#include <functional>
#include <print>
#include <string_view>
#include <vector>

/// i386 instructions and the flags they leave, case by case: each runs as a program of its
/// own, from registers it sets, and the registers and flags it ends with are compared with
/// what an i386 leaves. On x86-64 hosts the instructions run as they are, on others as the
/// translation implements them.
namespace bjit::tests
{
    namespace
    {
        namespace x86 = asmjit::x86;

        /// The flags an instruction defines: CF, PF, ZF, SF and OF. AF is not kept.
        constexpr std::uint32_t AllFlags = 0x8C5;
        constexpr std::uint32_t CarryOverflow = 0x801; ///< CF and OF.
        constexpr std::uint32_t Carry = 0x001;         ///< CF.
        constexpr std::uint32_t Zero = 0x040;          ///< ZF.
        /// The flags an instruction defines but OF, which shifts by more than one leave
        /// undefined.
        constexpr std::uint32_t ShiftFlags = 0x0C5;
        /// Where the cases' memory is: .data, past what the image puts there.
        constexpr guest::Address Buffer = SyntheticXBE::DataAddress + 0x100;

        /// The registers a case starts or ends with, of those it may use.
        struct Registers
        {
            std::uint32_t EAX; ///< EAX.
            std::uint32_t EBX; ///< EBX.
            std::uint32_t ECX; ///< ECX.
            std::uint32_t EDX; ///< EDX.
        };

        /// What a case should leave.
        struct Expected
        {
            Registers Out;          ///< The registers.
            std::uint32_t Flags;    ///< The flags, of which those in FlagMask are compared.
            std::uint32_t FlagMask; ///< The flags compared.
            /// The dword at Buffer, where the case writes it.
            std::uint32_t Memory = 0;
        };

        /// Runs code after setting the registers to @p in; Buffer holds @p memory first.
        /// Compares what it leaves in the registers, ESI holding its flags, and at Buffer,
        /// and prints what it left where that differs.
        ///
        /// @param name The case's name, printed with what it left.
        /// @param in The registers the case starts with.
        /// @param memory The dword at Buffer before the case.
        /// @param code Writes the case's instructions.
        /// @param expected What the case should leave.
        void Expect(std::string_view name, Registers in, std::uint32_t memory, const std::function<void(x86::Assembler&)>& code, const Expected& expected)
        {
            asmjit::CodeHolder holder;
            holder.init(asmjit::Environment(asmjit::Arch::kX86));
            x86::Assembler a(&holder);
            a.mov(x86::dword_ptr(Buffer), memory);
            a.mov(x86::eax, in.EAX);
            a.mov(x86::ebx, in.EBX);
            a.mov(x86::ecx, in.ECX);
            a.mov(x86::edx, in.EDX);
            code(a);
            a.pushfd();
            a.pop(x86::esi);
            a.ret();
            const asmjit::CodeBuffer& buffer = holder.text_section()->buffer();
            const std::vector<std::uint8_t> bytes(buffer.data(), buffer.data() + buffer.size());
            BJIT_CHECK(bytes.size() <= SyntheticXBE::TextSize);

            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(bytes)).value()));
            const auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            if (!stop)
            {
                return;
            }
            const guest::RegisterState& out = stop->Registers;
            const std::uint32_t stored = guest::Load<std::uint32_t>(Buffer);
            const bool matches = out.EAX == expected.Out.EAX && out.EBX == expected.Out.EBX && out.ECX == expected.Out.ECX && out.EDX == expected.Out.EDX && (out.ESI & expected.FlagMask) == (expected.Flags & expected.FlagMask) && stored == expected.Memory;
            if (!matches)
            {
                std::println(stderr, "{}: EAX {:#010x} EBX {:#010x} ECX {:#010x} EDX {:#010x} flags {:#05x} memory {:#010x}", name, out.EAX, out.EBX, out.ECX, out.EDX, out.ESI & expected.FlagMask, stored);
            }
            BJIT_CHECK(matches);
        }

        /// Expects a stop at the case's instruction with a divide error, an arithmetic fault,
        /// with EAX and EDX as they were.
        ///
        /// @param name The case's name, printed where it did not stop so.
        /// @param in The registers the case starts with.
        /// @param code Writes the case's instruction.
        /// @param prepare Optional dividend setup leaving the expected EAX and EDX unchanged.
        void ExpectFault(std::string_view name, Registers in, const std::function<void(x86::Assembler&)>& code, const std::function<void(x86::Assembler&)>& prepare = {})
        {
            asmjit::CodeHolder holder;
            holder.init(asmjit::Environment(asmjit::Arch::kX86));
            x86::Assembler a(&holder);
            a.mov(x86::eax, in.EAX);
            a.mov(x86::ebx, in.EBX);
            a.mov(x86::ecx, in.ECX);
            a.mov(x86::edx, in.EDX);
            if (prepare)
                prepare(a);
            const std::size_t at = holder.text_section()->buffer().size();
            code(a);
            a.ret();
            const asmjit::CodeBuffer& buffer = holder.text_section()->buffer();
            const std::vector<std::uint8_t> bytes(buffer.data(), buffer.data() + buffer.size());

            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(bytes)).value()));
            const auto stop = machine.Run();
            const bool matches = stop && stop->Reason == guest::StopReason::Fault && stop->Fault == guest::FaultKind::Arithmetic && stop->Registers.EIP == SyntheticXBE::TextAddress + at && stop->Registers.EAX == in.EAX && stop->Registers.EDX == in.EDX;
            if (!matches)
            {
                std::println(stderr, "{}: no divide error at {:#x}", name, SyntheticXBE::TextAddress + at);
            }
            BJIT_CHECK(matches);
        }

        /// The assembler the cases write their code with.
        using A = x86::Assembler;

        const TestCase AddSubtract("ADD, ADC, SUB, SBB, NEG and CMP leave i386 results and flags", []
        {
            Expect("add eax, ecx", { 0x7FFFFFFF, 0, 1, 0 }, 0, [](A& a)
            {
                a.add(x86::eax, x86::ecx);
            }, { { 0x80000000, 0, 1, 0 }, 0x884, AllFlags, 0 });
            Expect("add al, cl", { 0x123456FF, 0, 1, 0 }, 0, [](A& a)
            {
                a.add(x86::al, x86::cl);
            }, { { 0x12345600, 0, 1, 0 }, 0x45, AllFlags, 0 });
            Expect("add ah, ch", { 0x00007000, 0, 0x1000, 0 }, 0, [](A& a)
            {
                a.add(x86::ah, x86::ch);
            }, { { 0x8000, 0, 0x1000, 0 }, 0x880, AllFlags, 0 });
            Expect("stc; adc ax, cx", { 0x1234FFFF, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::ax, x86::cx);
            }, { { 0x12340000, 0, 0, 0 }, 0x45, AllFlags, 0 });
            Expect("stc; adc al, cl", { 0x7F, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::al, x86::cl);
            }, { { 0x80, 0, 0, 0 }, 0x880, AllFlags, 0 });
            Expect("stc; adc eax, ecx", { 0xFFFFFFFF, 0, 0xFFFFFFFF, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::eax, x86::ecx);
            }, { { 0xFFFFFFFF, 0, 0xFFFFFFFF, 0 }, 0x85, AllFlags, 0 });
            Expect("stc; sbb al, cl", { 0, 0, 1, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::al, x86::cl);
            }, { { 0xFE, 0, 1, 0 }, 0x81, AllFlags, 0 });
            Expect("stc; sbb eax, ecx", { 5, 0, 5, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::eax, x86::ecx);
            }, { { 0xFFFFFFFF, 0, 5, 0 }, 0x85, AllFlags, 0 });
            Expect("clc; sbb dx, cx", { 0, 0, 0x8000, 0x7FFF }, 0, [](A& a)
            {
                a.clc();
                a.sbb(x86::dx, x86::cx);
            }, { { 0, 0, 0x8000, 0xFFFF }, 0x885, AllFlags, 0 });
            Expect("sub eax, ecx", { 0x80000000, 0, 1, 0 }, 0, [](A& a)
            {
                a.sub(x86::eax, x86::ecx);
            }, { { 0x7FFFFFFF, 0, 1, 0 }, 0x804, AllFlags, 0 });
            Expect("sub ah, ch", { 0x00001000, 0, 0x2000, 0 }, 0, [](A& a)
            {
                a.sub(x86::ah, x86::ch);
            }, { { 0xF000, 0, 0x2000, 0 }, 0x85, AllFlags, 0 });
            Expect("cmp with negative immediate", { 0x7FFFFFFF, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, -1);
            }, { { 0x7FFFFFFF, 0, 0, 0 }, 0x885, AllFlags | 0x10, 0 });
            Expect("negative add carries out of the low nibble", { 1, 0, 0, 0 }, 0, [](A& a)
            {
                a.add(x86::eax, -1);
            }, { { 0, 0, 0, 0 }, 0x55, AllFlags | 0x10, 0 });
            Expect("byte compare against zero clears carry", { 0x8100, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.cmp(x86::ah, 0);
            }, { { 0x8100, 0, 0, 0 }, 0x84, AllFlags | 0x10, 0 });
            Expect("cmp eax, ecx", { 3, 0, 3, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, x86::ecx);
            }, { { 3, 0, 3, 0 }, 0x44, AllFlags, 0 });
            Expect("cmp al, 0x80", { 0x7F, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::al, 0x80);
            }, { { 0x7F, 0, 0, 0 }, 0x885, AllFlags, 0 });
            Expect("neg eax", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.neg(x86::eax);
            }, { { 0, 0, 0, 0 }, 0x44, AllFlags, 0 });
            Expect("neg al", { 0x80, 0, 0, 0 }, 0, [](A& a)
            {
                a.neg(x86::al);
            }, { { 0x80, 0, 0, 0 }, 0x881, AllFlags, 0 });
            Expect("sub [mem], ecx", { 0, Buffer, 1, 0 }, 0, [](A& a)
            {
                a.sub(x86::dword_ptr(x86::ebx), x86::ecx);
            }, { { 0, Buffer, 1, 0 }, 0x85, AllFlags, 0xFFFFFFFF });
            Expect("add cx, [mem]", { 0, Buffer, 0xFFFF0001, 0 }, 0x8000FFFF, [](A& a)
            {
                a.add(x86::cx, x86::word_ptr(x86::ebx));
            }, { { 0, Buffer, 0xFFFF0000, 0 }, 0x45, AllFlags, 0x8000FFFF });
        });

        const TestCase Logic("AND, OR, XOR, TEST, NOT, INC and DEC leave i386 results and flags", []
        {
            Expect("not and after copy", { 0, 0xFF, 0x800001FF, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.not_(x86::eax);
                a.and_(x86::eax, x86::ecx);
            }, { { 0x80000100, 0xFF, 0x800001FF, 0 }, 0x84, AllFlags });
            Expect("not and same register", { 0xFFFFFFFE, 0, 0, 0 }, 0, [](A& a)
            {
                a.not_(x86::eax);
                a.and_(x86::eax, x86::eax);
            }, { { 1, 0, 0, 0 }, 0, AllFlags });
            Expect("decrement mask", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.dec(x86::eax);
                a.not_(x86::eax);
                a.test(x86::eax, x86::eax);
            }, { { 0x80000000, 0, 0, 0 }, 0x84, AllFlags });
            Expect("decrement mask with live overflow", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.dec(x86::eax);
                a.not_(x86::eax);
            }, { { 0x80000000, 0, 0, 0 }, 0x805, AllFlags });
            Expect("address mask keeps carry", { 0, 16, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.lea(x86::eax, x86::ptr(x86::ebx, -1));
                a.not_(x86::eax);
            }, { { 0xFFFFFFF0, 16, 0, 0 }, 1, Carry });
            Expect("and eax, ecx", { 0xF0F0F0F0, 0, 0x0F0F0F0F, 0 }, 0, [](A& a)
            {
                a.and_(x86::eax, x86::ecx);
            }, { { 0, 0, 0xF0F0F0F, 0 }, 0x44, AllFlags, 0 });
            // AF, which they leave undefined, cleared as the processors clear it.
            Expect("AF; test eax, eax", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.push(0x10);
                a.popfd();
                a.test(x86::eax, x86::eax);
            }, { { 0, 0, 0, 0 }, 0x44, AllFlags | 0x10, 0 });
            Expect("stc; or ax, cx", { 0x8000, 0, 0x0001, 0 }, 0, [](A& a)
            {
                a.stc();
                a.or_(x86::ax, x86::cx);
            }, { { 0x8001, 0, 1, 0 }, 0x80, AllFlags, 0 });
            Expect("xor al, cl", { 0x12345603, 0, 0x01, 0 }, 0, [](A& a)
            {
                a.xor_(x86::al, x86::cl);
            }, { { 0x12345602, 0, 1, 0 }, 0, AllFlags, 0 });
            Expect("test ch, 0x80", { 0, 0, 0x8000, 0 }, 0, [](A& a)
            {
                a.test(x86::ch, 0x80);
            }, { { 0, 0, 0x8000, 0 }, 0x80, AllFlags, 0 });
            Expect("not high byte preserves flags", { 0x12340F56, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, x86::eax);
                a.not_(x86::ah);
                a.not_(x86::ecx);
            }, { { 0x1234F056, 0, 0xFFFFFFFF, 0 }, 0x44, AllFlags });
            Expect("high byte OR sets sign and parity", { 0x12340102, 0, 0, 0 }, 0, [](A& a)
            {
                a.or_(x86::ah, 0x80);
            }, { { 0x12348102, 0, 0, 0 }, 0x84, AllFlags });
            Expect("masked byte alone supplies zero", { 0x12348411, 0, 0, 0 }, 0, [](A& a)
            {
                a.and_(x86::ah, 0x53);
            }, { { 0x12340011, 0, 0, 0 }, 0x44, AllFlags });
            Expect("word XOR with split mask", { 0x12340102, 0, 0, 0 }, 0, [](A& a)
            {
                a.xor_(x86::ax, 0xA501);
            }, { { 0x1234A403, 0, 0, 0 }, 0x84, AllFlags });
            Expect("not dx", { 0, 0, 0, 0x12340F0F }, 0, [](A& a)
            {
                a.not_(x86::dx);
            }, { { 0, 0, 0, 0x1234F0F0 }, 0, 0, 0 });
            Expect("stc; inc eax", { 0x7FFFFFFF, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.inc(x86::eax);
            }, { { 0x80000000, 0, 0, 0 }, 0x885, AllFlags, 0 });
            Expect("clc; dec al", { 0x100, 0, 0, 0 }, 0, [](A& a)
            {
                a.clc();
                a.dec(x86::al);
            }, { { 0x1FF, 0, 0, 0 }, 0x84, AllFlags, 0 });
            Expect("cmp; inc ecx", { 1, 0, 0xFFFFFFFF, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, 2);
                a.inc(x86::ecx);
            }, { { 1, 0, 0, 0 }, 0x45, AllFlags, 0 });
            Expect("cmc", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, 1);
                a.cmc();
            }, { { 0, 0, 0, 0 }, 0x84, AllFlags, 0 });
        });

        /// Exercise auxiliary carry, preserved carry and composite branch conditions.
        const TestCase WordFlags("Word arithmetic carries flags across branch and shift boundaries", []
        {
            Expect("inc preserves carry and reports auxiliary carry", { 0x7FFFFFFF, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.inc(x86::eax);
                a.rol(x86::eax, 32);
            }, { { 0x80000000, 0, 0, 0 }, 0x895, AllFlags | 0x10, 0 });
            Expect("signed less or equal on overflow", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                const auto taken = a.new_label();
                a.cmp(x86::eax, 1);
                a.jle(taken);
                a.mov(x86::ecx, 1);
                a.bind(taken);
            }, { { 0x80000000, 0, 0, 0 }, 0x814, AllFlags | 0x10, 0 });
            Expect("bit mask and rotate", { 0xFFFF0003, 0, 0, 0 }, 0, [](A& a)
            {
                a.and_(x86::eax, 0xFFFF);
                a.ror(x86::eax, 1);
            }, { { 0x80000001, 0, 0, 0 }, 0x805, AllFlags, 0 });
        });

        const TestCase MemoryArithmetic("Dword memory arithmetic preserves the address and reports flags", []
        {
            Expect("dec with incoming carry", { Buffer, 0, 0, 0 }, 0x80000000, [](A& a)
            {
                a.stc();
                a.dec(x86::dword_ptr(x86::eax));
            }, { { Buffer, 0, 0, 0 }, 0x815, AllFlags | 0x10, 0x7fffffff });
            Expect("inc global", {}, 0x7fffffff, [](A& a)
            {
                a.clc();
                a.inc(x86::dword_ptr(Buffer));
            }, { {}, 0x894, AllFlags | 0x10, 0x80000000 });
            Expect("add with displaced address", { Buffer - 4, 1, 0, 0 }, 0xffffffff, [](A& a)
            {
                a.add(x86::dword_ptr(x86::eax, 4), x86::ebx);
            }, { { Buffer - 4, 1, 0, 0 }, 0x55, AllFlags | 0x10, 0 });
            Expect("subtract immediate", { Buffer, 0, 0, 0 }, 0, [](A& a)
            {
                a.sub(x86::dword_ptr(x86::eax), 4);
            }, { { Buffer, 0, 0, 0 }, 0x95, AllFlags | 0x10, 0xfffffffc });
            Expect("negate memory", { Buffer, 0, 0, 0 }, 1, [](A& a)
            {
                a.neg(x86::dword_ptr(x86::eax));
            }, { { Buffer, 0, 0, 0 }, 0x95, AllFlags | 0x10, 0xffffffff });
        });

        const TestCase NarrowCounters("Narrow counters keep carry and overflow only at signed limits", []
        {
            Expect("decrement word at the signed minimum", { Buffer, 0, 0, 0 }, 0xabcd8000, [](A& a)
            {
                a.stc();
                a.dec(x86::word_ptr(x86::eax));
            }, { { Buffer, 0, 0, 0 }, 0x815, AllFlags | 16, 0xabcd7fff });
            Expect("increment the high byte at the signed maximum", { 0x7f33, 0, 0, 0 }, 0, [](A& a)
            {
                a.clc();
                a.inc(x86::ah);
            }, { { 0x8033, 0, 0, 0 }, 0x890, AllFlags | 16 });
            Expect("byte wraps through zero without overflow", { 0xff, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.inc(x86::al);
                a.setz(x86::bl);
            }, { { 0, 1, 0, 0 }, 0x55, AllFlags | 16 });
        });

        const TestCase AlignedCarry("Dword increments carry across the low nibble at the exact boundary", []
        {
            for (const auto delta : { 4u, 8u, 12u, 16u, 24u, 0xfffffffcu })
            {
                for (const auto value : { 0u, 3u, 4u, 7u, 8u, 11u, 12u, 15u })
                {
                    const auto carry = (value + (delta & 15)) & 16;
                    const auto borrow = value < (delta & 15) ? 16u : 0u;
                    Expect("add dwords", { value, 0, 0, 0 }, 0, [=](A& a)
                    {
                        a.add(x86::eax, static_cast<std::int32_t>(delta));
                    }, { { value + delta, 0, 0, 0 }, carry, 16 });
                    Expect("subtract dwords", { value, 0, 0, 0 }, 0, [=](A& a)
                    {
                        a.sub(x86::eax, static_cast<std::int32_t>(delta));
                    }, { { value - delta, 0, 0, 0 }, borrow, 16 });
                }
            }
            Expect("aligned add overflows", { 0x7ffffff1, 0, 0, 0 }, 0, [](A& a)
            {
                a.add(x86::eax, 16);
            }, { { 0x80000001, 0, 0, 0 }, 0x880, AllFlags | 16 });
            Expect("aligned subtraction borrows", { 15, 0, 0, 0 }, 0, [](A& a)
            {
                a.sub(x86::eax, 16);
            }, { { 0xffffffff, 0, 0, 0 }, 0x85, AllFlags | 16 });
            Expect("byte borrow", { 0x703, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::ah, 8);
                a.setb(x86::bl);
            }, { { 0x703, 1, 0, 0 }, 0x95, AllFlags | 16 });
        });

        const TestCase CompareCarry("Comparisons carry the low nibble borrow through LAHF and PUSHFD", []
        {
            Expect("LAHF keeps signed overflow for SETO", { 0x80, 1, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::al, x86::bl);
                a.lahf();
                a.seto(x86::cl);
            }, { { 0x1280, 1, 1, 0 }, 0x810, AllFlags | 16 });
            for (const auto delta : { 1, 17, -1, -17 })
            {
                for (const auto value : { 0x20u, 0x21u, 0x2eu, 0x2fu })
                {
                    const auto borrow = (value & 15) < (delta & 15u) ? 16u : 0u;
                    Expect("compare immediate", { 0, value, 0, 0 }, 0, [=](A& a)
                    {
                        a.cmp(x86::ebx, delta);
                        a.lahf();
                        a.pushfd();
                        a.and_(x86::eax, 0x1000);
                        a.popfd();
                    }, { { borrow << 8, value, 0, 0 }, borrow, 16 });
                }
            }
        });

        const TestCase DeferredCarry("Auxiliary carry uses both inputs and the low byte of the result", []
        {
            Expect("test result has bit four", { 0x10, 0, 0, 0 }, 0, [](A& a)
            {
                a.test(x86::eax, x86::eax);
            }, { { 0x10, 0, 0, 0 }, 0, AllFlags | 16 });
            Expect("logical result clears prior carry and keeps sign and parity", { 0x80000011, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::ebx, 1);
                a.test(x86::eax, x86::eax);
                a.lahf();
            }, { { 0x80008611, 0, 0, 0 }, 0x84, AllFlags | 16 });
            Expect("a new add defines auxiliary carry after a logical result", { 15, 0, 0, 0 }, 0, [](A& a)
            {
                a.test(x86::eax, x86::eax);
                a.setp(x86::bl);
                a.add(x86::eax, 1);
            }, { { 16, 1, 0, 0 }, 16, AllFlags | 16 });
            Expect("high byte logical result", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.or_(x86::ah, 0x10);
            }, { { 0x1000, 0, 0, 0 }, 0, AllFlags | 16 });
            Expect("adc carry into bit four", { 0x0a, 5, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::eax, x86::ebx);
            }, { { 0x10, 5, 0, 0 }, 16, AllFlags | 16 });
            Expect("borrow mask", { 0x10, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::eax, x86::eax);
            }, { { 0xffffffff, 0, 0, 0 }, 0x95, AllFlags | 16 });
            Expect("zero shift preserves auxiliary carry", { 15, 0, 32, 0 }, 0, [](A& a)
            {
                a.add(x86::eax, 1);
                a.shl(x86::ebx, x86::cl);
            }, { { 16, 0, 32, 0 }, 16, AllFlags | 16 });
        });

        const TestCase CopyOperations("Three-operand arithmetic preserves both inputs and handles aliases", []
        {
            Expect("copy and mask", { 0x76543210, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.and_(x86::ebx, 0xff00);
            }, { { 0x76543210, 0x3200, 0, 0 }, 4, AllFlags });
            Expect("copy and subtract", { 0x80000000, 0, 1, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.sub(x86::ebx, x86::ecx);
            }, { { 0x80000000, 0x7fffffff, 1, 0 }, 0x804, AllFlags });
            Expect("constant and add", { 0xffffffff, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, 1);
                a.add(x86::ebx, x86::eax);
            }, { { 0xffffffff, 0, 0, 0 }, 0x45, AllFlags });
            Expect("copy feeds both operands", { 5, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.add(x86::ebx, x86::ebx);
            }, { { 5, 10, 0, 0 }, 4, AllFlags });
            Expect("copy feeds address", { Buffer, 0, 0, 0 }, 0xab, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.xor_(x86::ebx, x86::dword_ptr(x86::ebx));
            }, { { Buffer, Buffer ^ 0xab, 0, 0 }, 0, AllFlags, 0xab });
        });

        const TestCase CopiedOperands("Three-operand arithmetic reads the source of the register copy", []
        {
            Expect("negate copy", { 4, 0x80000000, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.neg(x86::eax);
            }, { { 0x80000000, 0x80000000, 0, 0 }, 0x885, AllFlags | 0x10 });
            Expect("increment copy with carry", { 0, 0x7fffffff, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.mov(x86::eax, x86::ebx);
                a.inc(x86::eax);
            }, { { 0x80000000, 0x7fffffff, 0, 0 }, 0x895, AllFlags | 0x10 });
            Expect("complement copy", { 7, 0x12345678, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.not_(x86::eax);
            }, { { 0xedcba987, 0x12345678, 0, 0 }, 0, 0 });
            Expect("multiply copy with overflow", { 3, 0x40000000, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.imul(x86::eax, x86::eax, 3);
            }, { { 0xc0000000, 0x40000000, 0, 0 }, CarryOverflow, CarryOverflow });
            Expect("multiply copy and add source", { 2, 5, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.imul(x86::eax, x86::eax, 7);
                a.add(x86::eax, x86::ebx);
                a.test(x86::eax, x86::eax);
            }, { { 40, 5, 0, 0 }, 4, AllFlags });
        });

        const TestCase MultiplyAdd("Products feed additions with register aliases and carry", []
        {
            Expect("multiply memory then add", { 0xfffffffe, 9, 0, 0 }, 5, [](A& a)
            {
                a.imul(x86::eax, x86::dword_ptr(Buffer));
                a.add(x86::eax, x86::ebx);
                a.test(x86::eax, x86::eax);
            }, { { 0xffffffff, 9, 0, 0 }, 0x84, AllFlags, 5 });
            Expect("multiply and add constants", { 0, 2, 0, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ebx, -3);
                a.add(x86::eax, 0x12345678);
                a.test(x86::ebx, x86::ebx);
            }, { { 0x12345672, 2, 0, 0 }, 0, AllFlags });
            Expect("add product to itself", { 5, 3, 0, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ebx);
                a.add(x86::eax, x86::eax);
                a.test(x86::eax, x86::eax);
            }, { { 30, 3, 0, 0 }, 4, AllFlags });
            Expect("add carry after multiply", { 0xffffffff, 1, 0, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ebx);
                a.add(x86::eax, x86::ebx);
                a.adc(x86::ecx, x86::edx);
            }, { { 0, 1, 1, 0 }, 0, AllFlags });
        });

        const TestCase ShiftedOperands("Shifted inputs preserve arithmetic flags, source copies and aliasing", []
        {
            Expect("signed field from copy", { 0, 0x40110003, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.shl(x86::eax, 15);
                a.sar(x86::eax, 15);
            }, { { 0xffff0003, 0x40110003, 0, 0 }, 0x84, ShiftFlags });
            Expect("masked shifts sign extend one bit", { 0x80000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 63);
                a.sar(x86::eax, 31);
            }, { { 0xffffffff, 0, 0, 0 }, 0x84, ShiftFlags });
            Expect("unequal shifts retain carry", { 3, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 2);
                a.sar(x86::eax, 3);
            }, { { 1, 0, 0, 0 }, 1, ShiftFlags });
            Expect("shifted signed overflow", { 0x20000000, 0x40000000, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 1);
                a.add(x86::eax, x86::ebx);
            }, { { 0x80000000, 0x40000000, 0, 0 }, 0x884, AllFlags });
            Expect("shifted copy and carry", { 0, 0xfffffff0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.sar(x86::eax, 4);
                a.add(x86::eax, x86::ebx);
            }, { { 0xffffffef, 0xfffffff0, 0, 0 }, 0x81, AllFlags });
            Expect("shifted alias", { 0x40000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 1);
                a.add(x86::eax, x86::eax);
            }, { { 0, 0, 0, 0 }, 0x845, AllFlags });
            Expect("shifted or", { 0x80000000, 1, 0, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, 24);
                a.or_(x86::eax, x86::ebx);
            }, { { 0x81, 1, 0, 0 }, 4, AllFlags });
        });

        const TestCase LoadedFields("Narrow memory loads feed TEST without changing adjacent register bits", []
        {
            Expect("high byte sign and parity", { 0x12345678, 0, 0, 0 }, 0x81, [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::ah, x86::byte_ptr(x86::esi));
                a.test(x86::ah, x86::ah);
            }, { { 0x12348178, 0, 0, 0 }, 0x84, AllFlags, 0x81 });
            Expect("zero word", { 0x89abcdef, 0, 0, 0 }, 0xff0000, [](A& a)
            {
                a.mov(x86::ax, x86::word_ptr(Buffer));
                a.test(x86::ax, x86::ax);
            }, { { 0x89ab0000, 0, 0, 0 }, 0x44, AllFlags, 0xff0000 });
            Expect("other byte tested", { 0x400, 0, 0, 0 }, 0x81, [](A& a)
            {
                a.mov(x86::al, x86::byte_ptr(Buffer));
                a.test(x86::ah, x86::ah);
            }, { { 0x481, 0, 0, 0 }, 0, AllFlags, 0x81 });
        });

        const TestCase ImmediateFields("Immediate shifts and masks extract and position fields with i386 flags", []
        {
            Expect("extract a byte from a copy", { 0, 0x89ABCDEF, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.shr(x86::eax, 48);
                a.and_(x86::eax, 0xFF);
            }, { { 0xAB, 0x89ABCDEF, 0, 0 }, 0, AllFlags });
            Expect("discard sign fill", { 0x80F0F001, 0, 0, 0 }, 0, [](A& a)
            {
                a.sar(x86::eax, 8);
                a.and_(x86::eax, 0xFFFFFF);
            }, { { 0x80F0F0, 0, 0, 0 }, 4, AllFlags });
            Expect("retain sign fill", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.sar(x86::eax, 31);
                a.and_(x86::eax, 3);
            }, { { 3, 0, 0, 0 }, 4, AllFlags });
            Expect("position a nibble", { 0xFFFE, 0, 0, 0 }, 0, [](A& a)
            {
                a.and_(x86::eax, 15);
                a.shl(x86::eax, 6);
            }, { { 0x380, 0, 0, 0 }, 0, ShiftFlags });
            Expect("shift into the sign bit", { 0xC0000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.and_(x86::eax, 0x7FFFFFFF);
                a.shl(x86::eax, 1);
            }, { { 0x80000000, 0, 0, 0 }, 0x884, AllFlags });
        });

        const TestCase FieldShifts("Byte and word shifts preserve neighboring fields when flags are overwritten", []
        {
            Expect("swap nibbles", { 0xdeadbe3c, 0x12345678, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::bl, x86::al);
                a.shr(x86::bl, 4);
                a.shl(x86::al, 4);
                a.or_(x86::bl, x86::al);
                a.xor_(x86::edx, x86::edx);
            }, { { 0xdeadbec0, 0x123456c3, 0, 0 }, 0x44, AllFlags });
            Expect("shifts past field width", { 0xff80aa, 0x12345678, 0x56ff, 0x1234ffff }, 0, [](A& a)
            {
                a.sar(x86::ah, 31);
                a.shr(x86::bx, 16);
                a.shl(x86::ch, 3);
                a.shl(x86::dl, 8);
                a.test(x86::eax, x86::eax);
            }, { { 0xffffaa, 0x12340000, 0xb0ff, 0x1234ff00 }, 4, AllFlags });
            Expect("variable shifts from cl", { 0xab80aa, 0x1fffe, 0x2021, 0x10401 }, 0, [](A& a)
            {
                a.sar(x86::ah, x86::cl);
                a.shr(x86::bx, x86::cl);
                a.shl(x86::ch, x86::cl);
                a.shl(x86::dl, x86::cl);
                a.test(x86::edx, x86::edx);
            }, { { 0xabc0aa, 0x17fff, 0x4021, 0x10402 }, 0, AllFlags });
        });

        const TestCase Shifts("Shifts and rotates leave i386 results and flags", []
        {
            Expect("shl eax, 1", { 0x80000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 1);
            }, { { 2, 0, 0, 0 }, 0x801, AllFlags, 0 });
            Expect("shl carry without overflow", { 0xC0000003, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 1);
            }, { { 0x80000006, 0, 0, 0 }, 0x85, AllFlags });
            Expect("shr from sign and low bit", { 0x80000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, 1);
            }, { { 0x40000000, 0, 0, 0 }, 0x805, AllFlags });
            Expect("rol equal top bits", { 0xC0000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.rol(x86::eax, 1);
            }, { { 0x80000003, 0, 0, 0 }, 1, CarryOverflow });
            Expect("ror low bit into sign", { 1, 0, 0, 0 }, 0, [](A& a)
            {
                a.ror(x86::eax, 1);
            }, { { 0x80000000, 0, 0, 0 }, 0x801, CarryOverflow });
            Expect("shl al, 4", { 0x1F, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::al, 4);
            }, { { 0xF0, 0, 0, 0 }, 0x85, ShiftFlags, 0 });
            Expect("shr eax, cl", { 0x80000003, 0, 33, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, x86::cl);
            }, { { 0x40000001, 0, 0x21, 0 }, 0x801, AllFlags, 0 });
            // Shifts by CL of a value shifted by CL before CL changed, as BLACK's bit reader
            // does: each shift's count goes to CL after the value it shifts is computed. The
            // last shift's flags read, then none.
            Expect("shr; mov cl; sub cl, ch; shl; shr", { 0x12345678, 0, 0x0305, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, x86::cl);
                a.mov(x86::cl, 0x20);
                a.sub(x86::cl, x86::ch);
                a.shl(x86::eax, x86::cl);
                a.shr(x86::eax, x86::cl);
            }, { { 3, 0, 0x031D, 0 }, 0x04, ShiftFlags, 0 });
            Expect("shr; mov cl; sub cl, ch; shl; shr; and", { 0x12345678, 0, 0x0305, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, x86::cl);
                a.mov(x86::cl, 0x20);
                a.sub(x86::cl, x86::ch);
                a.shl(x86::eax, x86::cl);
                a.shr(x86::eax, x86::cl);
                a.and_(x86::ecx, 0xFFFF);
            }, { { 3, 0, 0x031D, 0 }, 0x04, AllFlags, 0 });
            Expect("variable count masks", { 0x80000000, 0x12345678, 0x123, 0 }, 0, [](A& a)
            {
                a.mov(x86::edx, 1);
                a.shl(x86::edx, x86::cl);
                a.sar(x86::eax, x86::cl);
                a.rol(x86::ebx, x86::cl);
                a.ror(x86::ecx, x86::cl);
                a.test(x86::edx, x86::edx);
            }, { { 0xf0000000, 0x91a2b3c0, 0x60000024, 8 }, 0, AllFlags });
            Expect("zero shift and destination count alias", { 0, 0, 32, 0 }, 0, [](A& a)
            {
                a.mov(x86::edx, 1);
                a.shl(x86::edx, x86::cl);
                a.mov(x86::ecx, 1);
                a.shl(x86::ecx, x86::cl);
                a.test(x86::ecx, x86::ecx);
            }, { { 0, 0, 2, 1 }, 0, AllFlags });
            Expect("copy and logical shift", { 0x80000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.shr(x86::ebx, 1);
            }, { { 0x80000001, 0x40000000, 0, 0 }, 0x805, ShiftFlags | 0x800 });
            Expect("copy and arithmetic shift", { 0x80000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.sar(x86::ebx, 1);
            }, { { 0x80000001, 0xc0000000, 0, 0 }, 0x85, ShiftFlags | 0x800 });
            Expect("copy before zero shift or aliased count", { 35, 0, 1, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, x86::eax);
                a.shr(x86::ebx, 32);
                a.mov(x86::ecx, x86::eax);
                a.shl(x86::ecx, x86::cl);
                a.test(x86::eax, x86::eax);
            }, { { 35, 35, 280, 0 }, 0, AllFlags });
            Expect("sar ax, 3", { 0x8008, 0, 0, 0 }, 0, [](A& a)
            {
                a.sar(x86::ax, 3);
            }, { { 0xF001, 0, 0, 0 }, 0x80, ShiftFlags, 0 });
            Expect("sar eax, 31", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.sar(x86::eax, 31);
            }, { { 0xFFFFFFFF, 0, 0, 0 }, 0x84, ShiftFlags, 0 });
            Expect("shl sign out by cl", { 0, 0, 0x21, 0x80000000 }, 0, [](A& a)
            {
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x21, 0 }, 0x845, ShiftFlags | 0x800, 0 });
            Expect("shl carry by 31", { 0, 0, 31, 3 }, 0, [](A& a)
            {
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 31, 0x80000000 }, 0x85, ShiftFlags, 0 });
            Expect("stc; shl edx, cl by 0", { 0, 0, 0x20, 0x1234 }, 0, [](A& a)
            {
                a.stc();
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x20, 0x1234 }, 1, AllFlags, 0 });
            // The flags kept for a zero count are an ADD's on ESP, which no host ADD may
            // compute where its sum only goes into addresses.
            Expect("cmp; sub esp, 4; add esp, 4; shl edx, cl by 0", { 0, 0, 0x20, 0x1234 }, 0, [](A& a)
            {
                a.cmp(x86::eax, 1);
                a.sub(x86::esp, 4);
                a.add(x86::esp, 4);
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x20, 0x1234 }, 0, Carry | Zero | 0x880, 0 });
            Expect("xor; sub esp, 4; add esp, 4; shl edx, cl by 0", { 0, 0, 0x20, 0x1234 }, 0, [](A& a)
            {
                a.xor_(x86::eax, x86::eax);
                a.sub(x86::esp, 4);
                a.add(x86::esp, 4);
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x20, 0x1234 }, 0, Carry | Zero | 0x880, 0 });
            Expect("shl ecx, cl", { 0, 0, 3, 0 }, 0, [](A& a)
            {
                a.shl(x86::ecx, x86::cl);
            }, { { 0, 0, 0x18, 0 }, 0x04, ShiftFlags, 0 });
            Expect("stc; ror eax, cl by 0", { 0x12345678, 0, 0x20, 0 }, 0, [](A& a)
            {
                a.stc();
                a.ror(x86::eax, x86::cl);
            }, { { 0x12345678, 0, 0x20, 0 }, 1, Carry, 0 });
            Expect("shr dh, 1", { 0, 0, 0, 0x8100 }, 0, [](A& a)
            {
                a.shr(x86::dh, 1);
            }, { { 0, 0, 0, 0x4000 }, 0x801, AllFlags, 0 });
            Expect("rol al, 1", { 0x81, 0, 0, 0 }, 0, [](A& a)
            {
                a.rol(x86::al, 1);
            }, { { 3, 0, 0, 0 }, 0x801, CarryOverflow, 0 });
            Expect("ror eax, 8", { 0x12345678, 0, 0, 0 }, 0, [](A& a)
            {
                a.ror(x86::eax, 8);
            }, { { 0x78123456, 0, 0, 0 }, 0, Carry, 0 });
            Expect("rol ax, cl", { 0x8001, 0, 20, 0 }, 0, [](A& a)
            {
                a.rol(x86::ax, x86::cl);
            }, { { 0x18, 0, 0x14, 0 }, 0, Carry, 0 });
            Expect("ror cl, 1", { 0, 0, 0x01, 0 }, 0, [](A& a)
            {
                a.ror(x86::cl, 1);
            }, { { 0, 0, 0x80, 0 }, 0x801, CarryOverflow, 0 });
            Expect("stc; rcl al, 1", { 0x81, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.rcl(x86::al, 1);
            }, { { 3, 0, 0, 0 }, 0x801, CarryOverflow, 0 });
            Expect("clc; rcr eax, 1", { 3, 0, 0, 0 }, 0, [](A& a)
            {
                a.clc();
                a.rcr(x86::eax, 1);
            }, { { 1, 0, 0, 0 }, 1, CarryOverflow, 0 });
            Expect("stc; rcl ax, cl by 18", { 0x8001, 0, 18, 0 }, 0, [](A& a)
            {
                a.stc();
                a.rcl(x86::ax, x86::cl);
            }, { { 3, 0, 18, 0 }, 1, Carry, 0 });
            Expect("stc; rcr dl, 3", { 0, 0, 0, 0x10 }, 0, [](A& a)
            {
                a.stc();
                a.rcr(x86::dl, 3);
            }, { { 0, 0, 0, 0x22 }, 0, Carry, 0 });
            Expect("shld eax, edx, 4", { 0x12345678, 0, 0, 0x9ABCDEF0 }, 0, [](A& a)
            {
                a.shld(x86::eax, x86::edx, 4);
            }, { { 0x23456789, 0, 0, 0x9ABCDEF0 }, 1, ShiftFlags, 0 });
            Expect("shrd eax, edx, cl", { 0x12345678, 0, 1, 0x9ABCDEF1 }, 0, [](A& a)
            {
                a.shrd(x86::eax, x86::edx, x86::cl);
            }, { { 0x891A2B3C, 0, 1, 0x9ABCDEF1 }, 0x884, AllFlags, 0 });
            Expect("shl [mem], 2", { 0, Buffer, 0, 0 }, 0xC0000001, [](A& a)
            {
                a.shl(x86::dword_ptr(x86::ebx), 2);
            }, { { 0, Buffer, 0, 0 }, 1, ShiftFlags, 4 });
        });

        const TestCase MultiplyDivide("MUL, IMUL, DIV and IDIV leave i386 results, flags and faults", []
        {
            Expect("imul eax, ecx, 3", { 0, 0, 0x40000000, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ecx, 3);
            }, { { 0xC0000000, 0, 0x40000000, 0 }, 0x801, CarryOverflow, 0 });
            Expect("imul eax, ecx", { 0xFFFFFFFE, 0, 3, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ecx);
            }, { { 0xFFFFFFFA, 0, 3, 0 }, 0, CarryOverflow, 0 });
            Expect("imul ecx", { 0x10000, 0, 0xFFFF0000, 0 }, 0, [](A& a)
            {
                a.imul(x86::ecx);
            }, { { 0, 0, 0xFFFF0000, 0xFFFFFFFF }, 0x801, CarryOverflow, 0 });
            Expect("mul ecx", { 0xFFFFFFFF, 0, 0xFFFFFFFF, 0x55 }, 0, [](A& a)
            {
                a.mul(x86::ecx);
            }, { { 1, 0, 0xFFFFFFFF, 0xFFFFFFFE }, 0x801, CarryOverflow, 0 });
            Expect("mul cl", { 0x12340080, 0, 2, 0 }, 0, [](A& a)
            {
                a.mul(x86::cl);
            }, { { 0x12340100, 0, 2, 0 }, 0x801, CarryOverflow, 0 });
            Expect("imul cl", { 0x123400FF, 0, 0x80, 0 }, 0, [](A& a)
            {
                a.imul(x86::cl);
            }, { { 0x12340080, 0, 0x80, 0 }, 0x801, CarryOverflow, 0 });
            Expect("imul cx", { 0x7FFF, 0, 2, 0xAAAA0000 }, 0, [](A& a)
            {
                a.imul(x86::cx);
            }, { { 0xFFFE, 0, 2, 0xAAAA0000 }, 0x801, CarryOverflow, 0 });
            Expect("div ecx", { 0x00000005, 0, 7, 0x00000001 }, 0, [](A& a)
            {
                a.div(x86::ecx);
            }, { { 0x24924925, 0, 7, 2 }, 0, 0, 0 });
            Expect("idiv ecx", { 0xFFFFFFF9, 0, 2, 0xFFFFFFFF }, 0, [](A& a)
            {
                a.idiv(x86::ecx);
            }, { { 0xFFFFFFFD, 0, 2, 0xFFFFFFFF }, 0, 0, 0 });
            Expect("idiv cl", { 0x1234FF85, 0, 0x07, 0 }, 0, [](A& a)
            {
                a.idiv(x86::cl);
            }, { { 0x1234FCEF, 0, 7, 0 }, 0, 0, 0 });
            Expect("div cx", { 0x00000003, 0, 0x10, 0x00000002 }, 0, [](A& a)
            {
                a.div(x86::cx);
            }, { { 0x2000, 0, 0x10, 3 }, 0, 0, 0 });
            Expect("div eax aliases divisor", { 7, 0, 0, 1 }, 0, [](A& a)
            {
                a.div(x86::eax);
            }, { { 0x24924925, 0, 0, 4 }, 0, 0 });
            Expect("idiv edx aliases divisor", { 0xFFFFFFF9, 0, 0, 0xFFFFFFFF }, 0, [](A& a)
            {
                a.idiv(x86::edx);
            }, { { 7, 0, 0, 0 }, 0, 0 });
            Expect("idiv negative byte", { 0x1234007b, 0, 0xf9, 0 }, 0, [](A& a)
            {
                a.idiv(x86::cl);
            }, { { 0x123404ef, 0, 0xf9, 0 }, 0, 0 });
            Expect("idiv negative word", { 0x1234ff85, 0, 0xfff9, 0xaaaaFFFF }, 0, [](A& a)
            {
                a.idiv(x86::cx);
            }, { { 0x12340011, 0, 0xfff9, 0xaaaafffc }, 0, 0 });
            Expect("div dword [mem]", { 100, Buffer, 0, 0 }, 7, [](A& a)
            {
                a.div(x86::dword_ptr(x86::ebx));
            }, { { 0xE, Buffer, 0, 2 }, 0, 0, 7 });
            ExpectFault("div zero after clearing the high word", { 123, 0, 0, 0 }, [](A& a)
            {
                a.div(x86::ecx);
            }, [](A& a)
            {
                a.xor_(x86::edx, x86::edx);
            });
            ExpectFault("idiv overflow after cdq", { 0x80000000, 0, 0xFFFFFFFF, 0xFFFFFFFF }, [](A& a)
            {
                a.idiv(x86::ecx);
            }, [](A& a)
            {
                a.cdq();
            });
            Expect("idiv minimum by one after cdq", { 0x80000000, 0, 1, 0 }, 0, [](A& a)
            {
                a.cdq();
                a.idiv(x86::ecx);
            }, { { 0x80000000, 0, 1, 0 }, 0, 0 });
            ExpectFault("idiv word minimum by minus one", { 0, 0, 0xffff, 0x8000 }, [](A& a)
            {
                a.idiv(x86::cx);
            });
            ExpectFault("div edx aliases high half", { 1, 0, 0, 2 }, [](A& a)
            {
                a.div(x86::edx);
            });
            ExpectFault("div ecx by zero", { 1, 0, 0, 0 }, [](A& a)
            {
                a.div(x86::ecx);
            });
            ExpectFault("div ecx overflowing", { 0, 0, 1, 1 }, [](A& a)
            {
                a.div(x86::ecx);
            });
            ExpectFault("idiv ecx overflowing", { 0x80000000, 0, 0xFFFFFFFF, 0xFFFFFFFF }, [](A& a)
            {
                a.idiv(x86::ecx);
            });
            // With the flags written after them, the host's own division.
            Expect("div ecx, then cmp", { 0x00000005, 0, 7, 0x00000001 }, 0, [](A& a)
            {
                a.div(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            }, { { 0x24924925, 0, 7, 2 }, 0x44, AllFlags, 0 });
            Expect("idiv ecx, then cmp", { 0xFFFFFFF9, 0, 2, 0xFFFFFFFF }, 0, [](A& a)
            {
                a.idiv(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            }, { { 0xFFFFFFFD, 0, 2, 0xFFFFFFFF }, 0x44, AllFlags, 0 });
            ExpectFault("div ecx by zero, then cmp", { 1, 0, 0, 0 }, [](A& a)
            {
                a.div(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            });
            ExpectFault("idiv ecx overflowing, then cmp", { 0x80000000, 0, 0xFFFFFFFF, 0xFFFFFFFF }, [](A& a)
            {
                a.idiv(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            });
        });

        const TestCase EqualBranches("Integer guards preserve the flags of the comparison that took the exit", []
        {
            const auto guards = [](x86::Assembler& a)
            {
                const auto exit = a.new_label();
                a.test(x86::eax, x86::eax);
                a.jz(exit);
                a.cmp(x86::eax, -1);
                a.jz(exit);
                a.cmp(x86::ah, x86::bl);
                a.jz(exit);
                a.test(x86::dword_ptr(Buffer), 0x10000);
                a.jz(exit);
                a.sub(x86::ecx, 1);
                a.bind(exit);
            };
            for (const auto value : { 0u, 0xffffffffu, 0x1255u })
            {
                const Registers in{ value, 0x12, 0, 0 };
                Expect("guard equality", in, 0x10000, guards, { in, 0x44, AllFlags, 0x10000 });
            }
            const Registers in{ 1, 0x12, 0, 0 };
            Expect("guard zero", in, 0, guards, { in, 0x44, AllFlags });
            Expect("guard fallthrough", in, 0x10000, guards, { { 1, 0x12, 0xffffffff, 0 }, 0x85, AllFlags, 0x10000 });
        });

        const TestCase SharedExit("Guards reaching the same target keep the flags of their own path", []
        {
            const auto check = [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::eax, x86::eax);
                a.jz(done);
                a.cmp(x86::ebx, x86::ecx);
                a.jnz(done);
                a.mov(x86::eax, 2);
                a.mov(x86::edx, 3);
                a.bind(done);
            };
            Expect("zero exit", { 0, 0, 1, 0 }, 0, check, { { 0, 0, 1, 0 }, 0x44, AllFlags | 16 });
            Expect("borrow exit", { 1, 0, 1, 0 }, 0, check, { { 1, 0, 1, 0 }, 0x95, AllFlags | 16 });
            Expect("equal fallthrough", { 1, 1, 1, 0 }, 0, check, { { 2, 1, 1, 3 }, 0x44, AllFlags | 16 });
        });

        const TestCase ComparedFields("Repeated field guards recover flags from the field that took the exit", []
        {
            const auto check = [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::byte_ptr(Buffer), x86::al);
                a.jb(done);
                a.cmp(x86::byte_ptr(Buffer + 1), x86::al);
                a.jb(done);
                a.cmp(x86::byte_ptr(Buffer + 2), x86::bl);
                a.jb(done);
                a.add(x86::edx, 1);
                a.bind(done);
            };
            Expect("first field underflows", { 1, 2, 0, 0 }, 0x020100, check, { { 1, 2, 0, 0 }, 0x95, AllFlags | 16, 0x020100 });
            Expect("second field overflows", { 0x80, 2, 0, 0 }, 0x027F80, check, { { 0x80, 2, 0, 0 }, 0x885, AllFlags | 16, 0x027F80 });
            Expect("different source register", { 0x10, 2, 0, 0 }, 0x011010, check, { { 0x10, 2, 0, 0 }, 0x95, AllFlags | 16, 0x011010 });
            Expect("all fields pass", { 1, 2, 0, 0 }, 0x020101, check, { { 1, 2, 0, 1 }, 0, AllFlags | 16, 0x020101 });
        });

        const TestCase ScheduledBranches("A branch after guest moves tests the original result and retains sign and parity", []
        {
            const auto check = [](x86::Assembler& a)
            {
                const auto done = a.new_label();
                a.test(x86::eax, x86::eax);
                a.mov(x86::al, 1);
                a.jz(done);
                a.test(x86::bl, x86::bl);
                a.mov(x86::ebx, 0);
                a.jnz(done);
                a.cmp(x86::edx, 3);
                a.push(x86::eax);
                a.pop(x86::edx);
                a.jz(done);
                a.add(x86::ecx, 1);
                a.bind(done);
            };
            Expect("scheduled zero", { 0, 0x80, 0, 0 }, 0, check, { { 1, 0x80, 0, 0 }, 0x44, AllFlags });
            Expect("scheduled negative", { 2, 0x80, 0, 0 }, 0, check, { { 1, 0, 0, 0 }, 0x80, AllFlags });
            Expect("scheduled parity", { 2, 3, 0, 0 }, 0, check, { { 1, 0, 0, 0 }, 4, AllFlags });
            Expect("scheduled comparison", { 2, 0, 0, 3 }, 0, check, { { 1, 0, 0, 1 }, 0x44, AllFlags });
            Expect("scheduled fallthrough", { 2, 0, 0, 0 }, 0, check, { { 1, 0, 1, 1 }, 0, AllFlags });
        });

        const TestCase ScheduledRanges("Relational branches retain comparison flags across writes to their inputs", []
        {
            const auto check = [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::eax, x86::ebx);
                a.mov(x86::eax, 0);
                a.mov(x86::ebx, 0);
                a.jb(done);
                a.cmp(x86::cl, 1);
                a.lea(x86::ecx, x86::ptr(x86::ecx, 1));
                a.jg(done);
                a.add(x86::edx, 1);
                a.bind(done);
            };
            Expect("borrow before overwrite", { 0, 1, 2, 0 }, 0, check, { { 0, 0, 2, 0 }, 0x95, AllFlags | 16 });
            Expect("byte compare before LEA", { 2, 1, 0x10, 0 }, 0, check, { { 0, 0, 0x11, 0 }, 0x14, AllFlags | 16 });
            Expect("signed byte overflow", { 2, 1, 0x80, 0 }, 0, check, { { 0, 0, 0x81, 1 }, 0, AllFlags | 16 });
        });

        const TestCase BitBranches("Single bit guards recover sign, parity and zero on taken exits", []
        {
            const auto guard = [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::ah, 0x80);
                a.jnz(done);
                a.test(x86::byte_ptr(Buffer), 2);
                a.jz(done);
                a.test(x86::edx, 0x80000000);
                a.mov(x86::ecx, 1);
                a.jnz(done);
                a.test(x86::eax, 8);
                a.mov(x86::al, 0);
                a.jnz(done);
                a.add(x86::ebx, 1);
                a.bind(done);
            };
            Expect("negative high byte", { 0x8000, 0, 0, 0 }, 2, guard, { { 0x8000, 0, 0, 0 }, 0x80, AllFlags, 2 });
            Expect("zero memory bit", { 0x80, 0, 0, 0 }, 1, guard, { { 0x80, 0, 0, 0 }, 0x44, AllFlags, 1 });
            Expect("word sign", { 0, 0, 0, 0x80000000 }, 2, guard, { { 0, 0, 1, 0x80000000 }, 0x84, AllFlags, 2 });
            Expect("overwritten bit", { 8, 0, 0, 0 }, 2, guard, { { 0, 0, 1, 0 }, 0, AllFlags, 2 });
            Expect("fallthrough", { 0, 0, 0, 0 }, 2, guard, { { 0, 1, 1, 0 }, 0, AllFlags, 2 });
        });

        const TestCase ScalarSlots("SSE and x87 transfers keep stack values and clear the high lanes of MOVSS loads", []
        {
            Expect("scalar return through a stack address", { 0x3f800000, 0, 0, 0 }, 0, [](A& a)
            {
                a.push(x86::ebx);
                a.movd(x86::xmm0, x86::eax);
                a.movss(x86::xmm1, x86::xmm0);
                a.addss(x86::xmm1, x86::xmm1);
                a.lea(x86::edx, x86::ptr(x86::esp));
                a.addss(x86::xmm1, x86::xmm0);
                a.movss(x86::dword_ptr(x86::edx), x86::xmm1);
                a.fld(x86::dword_ptr(x86::esp));
                a.fstp(x86::dword_ptr(x86::esp));
                a.movss(x86::xmm1, x86::dword_ptr(x86::esp));
                a.movd(x86::ebx, x86::xmm1);
                a.movmskps(x86::ecx, x86::xmm1);
                a.pop(x86::edx);
            }, { { 0x3f800000, 0x40400000, 0, 0x40400000 }, 0, 0 });
            Expect("same register reload", { 0xbf800000, 0, 0, 0 }, 0, [](A& a)
            {
                a.push(x86::ebx);
                a.movd(x86::xmm0, x86::eax);
                a.shufps(x86::xmm0, x86::xmm0, 0);
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.movss(x86::xmm0, x86::dword_ptr(x86::esp));
                a.movmskps(x86::ebx, x86::xmm0);
                a.pop(x86::edx);
            }, { { 0xbf800000, 1, 0, 0xbf800000 }, 0, 0 });
            Expect("distinct stack slots", { 0x3f800000, 0x40000000, 0, 0 }, 0, [](A& a)
            {
                a.movd(x86::xmm0, x86::eax);
                a.push(x86::ebx);
                a.lea(x86::esp, x86::ptr(x86::esp, -4));
                a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                a.fld(x86::dword_ptr(x86::esp, 4));
                a.fstp(x86::dword_ptr(Buffer));
                a.pop(x86::ecx);
                a.pop(x86::edx);
            }, { { 0x3f800000, 0x40000000, 0x3f800000, 0x40000000 }, 0, 0, 0x40000000 });
        });

        const TestCase ByteFlags("Byte tests and constants preserve the surrounding word", []
        {
            Expect("masked high byte", { 0x1234c0ff, 0, 0, 0 }, 0, [](A& a)
            {
                a.test(x86::ah, 0x84);
            }, { { 0x1234c0ff, 0, 0, 0 }, 0x80, AllFlags });
            Expect("masked low byte", { 0x1234ffff, 0, 0, 0 }, 0, [](A& a)
            {
                a.test(x86::al, 0x44);
            }, { { 0x1234ffff, 0, 0, 0 }, 4, AllFlags });
            Expect("clear byte and set high byte", { 0x1234ffff, 0, 0, 0 }, 0, [](A& a)
            {
                a.xor_(x86::al, x86::al);
                a.mov(x86::ah, 1);
                a.push(1);
                a.pop(x86::ebx);
            }, { { 0x12340100, 1, 0, 0 }, 0x44, AllFlags });
        });

        const TestCase TestSelect("Zero selections use the tested byte and preserve other register bytes", []
        {
            const auto select = [](A& a)
            {
                a.test(x86::ah, 0x44);
                a.setnz(x86::bh);
                a.test(x86::al, x86::al);
                a.cmovz(x86::ecx, x86::edx);
                a.test(x86::byte_ptr(Buffer), 0x81);
                a.setz(x86::dl);
                a.movzx(x86::edx, x86::dl);
                a.or_(x86::eax, x86::eax);
            };
            Expect("upper mask and zero low byte", { 0x4000, 0xffff, 3, 7 }, 1, select, { { 0x4000, 0x1ff, 7, 0 }, 4, AllFlags, 1 });
            Expect("clear mask and nonzero low byte", { 0x1004, 0xffff, 3, 7 }, 2, select, { { 0x1004, 0xff, 3, 1 }, 0, AllFlags, 2 });
        });

        const TestCase SignedTests("TEST guards preserve their result across moves and clear carry", []
        {
            const auto guards = [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::eax, x86::eax);
                a.mov(x86::eax, 1);
                a.jle(done);
                a.test(x86::bh, 8);
                a.jbe(done);
                a.test(x86::edx, 0x80000000);
                a.js(done);
                a.add(x86::ecx, 1);
                a.bind(done);
            };
            Expect("negative", { 0x80000003, 0, 0, 0 }, 0, guards, { { 1, 0, 0, 0 }, 0x84, AllFlags });
            Expect("zero", { 0, 0, 0, 0 }, 0, guards, { { 1, 0, 0, 0 }, 0x44, AllFlags });
            Expect("clear carry", { 1, 8, 0, 0 }, 0, guards, { { 1, 8, 0, 0 }, 0x44, AllFlags });
            Expect("sign mask", { 1, 0x800, 0, 0xffffffff }, 0, guards, { { 1, 0x800, 0, 0xffffffff }, 0x84, AllFlags });
            Expect("positive", { 1, 0x800, 0, 0 }, 0, guards, { { 1, 0x800, 1, 0 }, 0, AllFlags });
        });

        const TestCase SignGuard("A signed TEST exits on bit 31 and retains the original result", []
        {
            const auto guards = [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::eax, x86::eax);
                a.mov(x86::eax, 0);
                a.jl(done);
                a.test(x86::edx, x86::edx);
                a.jge(done);
                a.add(x86::ecx, 1);
                a.bind(done);
            };
            Expect("old sign", { 0x80000001, 0, 3, 0 }, 0, guards, { { 0, 0, 3, 0 }, 0x80, AllFlags });
            Expect("zero", { 1, 0, 3, 0 }, 0, guards, { { 0, 0, 3, 0 }, 0x44, AllFlags });
            Expect("positive", { 0, 0, 3, 3 }, 0, guards, { { 0, 0, 3, 3 }, 4, AllFlags });
            Expect("fallthrough", { 1, 0, 3, 0x80000000 }, 0, guards, { { 0, 0, 4, 0x80000000 }, 0, AllFlags });
        });

        const TestCase GuardResult("A taken word TEST clears AF and a zero DEC retains only the incoming carry", []
        {
            const auto guard = [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::eax, x86::eax);
                a.jnz(done);
                a.cmp(x86::ecx, x86::edx);
                a.dec(x86::ebx);
                a.jz(done);
                a.xor_(x86::edx, x86::edx);
                a.bind(done);
            };
            Expect("word bit four", { 0x80000011, 1, 0, 1 }, 0, guard, { { 0x80000011, 1, 0, 1 }, 0x84, AllFlags | 16 });
            Expect("zero with carry", { 0, 1, 0, 16 }, 0, guard, { { 0, 0, 0, 16 }, 0x45, AllFlags | 16 });
            Expect("zero without carry", { 0, 1, 16, 1 }, 0, guard, { { 0, 0, 16, 1 }, 0x44, AllFlags | 16 });
        });

        const TestCase NarrowGuards("Byte and word comparisons keep width-specific flags on exit", []
        {
            const auto guards = [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::ah, 1);
                a.jl(done);
                a.cmp(x86::al, x86::bh);
                a.jb(done);
                a.cmp(x86::word_ptr(Buffer), x86::cx);
                a.jg(done);
                a.cmp(x86::dx, -1);
                a.jne(done);
                a.add(x86::eax, 1);
                a.bind(done);
            };
            const Registers high{ 0x80ff, 0, 0, 0 };
            const Registers low{ 0x0111, 0x1200, 0, 0 };
            const Registers overflow{ 0x0100, 0, 0xffff, 0 };
            const Registers unequal{ 0x0100, 0, 0, 0 };
            Expect("signed high byte overflow", high, 0, guards, { high, 0x810, AllFlags });
            Expect("low byte borrow", low, 0, guards, { low, 0x95, AllFlags });
            Expect("word memory overflow", overflow, 0x7fff, guards, { overflow, 0x885, AllFlags, 0x7fff });
            Expect("word negative immediate", unequal, 0, guards, { unequal, 0x11, AllFlags });
            Expect("word match", { 0x0100, 0, 0, 0xffff }, 0, guards, { { 0x0101, 0, 0, 0xffff }, 0, AllFlags });
        });

        const TestCase RangeBranches("Ordered guards retain the comparison flags on each exit", []
        {
            const auto guards = [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::eax, x86::dword_ptr(Buffer));
                a.jb(done);
                a.cmp(x86::dword_ptr(Buffer), x86::ebx);
                a.jg(done);
                a.cmp(x86::ecx, -17);
                a.jl(done);
                a.cmp(x86::edx, 0x10001);
                a.jne(done);
                a.add(x86::eax, 1);
                a.bind(done);
            };
            const Registers below{ 0, 0, 0, 0 };
            const Registers above{ 0x80000000, 0xffffffff, 0, 0 };
            const Registers negative{ 0, 0, 0x80000000, 0 };
            const Registers unequal{ 0, 0, 0, 0x10000 };
            Expect("unsigned memory limit", below, 1, guards, { below, 0x95, AllFlags, 1 });
            Expect("signed overflow", above, 0x7fffffff, guards, { above, 0x885, AllFlags, 0x7fffffff });
            Expect("negative limit", negative, 0, guards, { negative, 0x95, AllFlags });
            Expect("large immediate", unequal, 0, guards, { unequal, 0x95, AllFlags });
            Expect("in range", { 0, 0, 0, 0x10001 }, 0, guards, { { 1, 0, 0, 0x10001 }, 0, AllFlags });
        });

        const TestCase CaseLadder("Zero exits distinguish subtraction from a decrement that preserves carry", []
        {
            const auto cases = [](A& a)
            {
                const auto hit = a.new_label();
                a.stc();
                a.sub(x86::eax, -1);
                a.jz(hit);
                a.dec(x86::eax);
                a.jz(hit);
                a.dec(x86::eax);
                a.jz(hit);
                a.xor_(x86::ebx, x86::ebx);
                a.bind(hit);
            };
            Expect("equal subtraction", { 0xffffffff, 9, 0, 0 }, 0, cases, { { 0, 9, 0, 0 }, 0x44, AllFlags | 16 });
            Expect("first decrement", { 0, 9, 0, 0 }, 0, cases, { { 0, 9, 0, 0 }, 0x45, AllFlags | 16 });
            Expect("second decrement", { 1, 9, 0, 0 }, 0, cases, { { 0, 9, 0, 0 }, 0x45, AllFlags | 16 });
            Expect("no case", { 2, 9, 0, 0 }, 0, cases, { { 1, 0, 0, 0 }, 0x44, AllFlags });
            Expect("live fallthrough", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                const auto done = a.new_label();
                a.stc();
                a.dec(x86::eax);
                a.jz(done);
                a.mov(x86::ebx, x86::eax);
                a.bind(done);
            }, { { 0x7fffffff, 0x7fffffff, 0, 0 }, 0x815, AllFlags | 16 });
        });

        const TestCase ComparisonLoops("Linked signed and unsigned loops preserve comparison flags on exit", []
        {
            const auto search = [](A& a)
            {
                const auto loop = a.new_label();
                const auto end = a.new_label();
                a.bind(loop);
                a.cmp(x86::ecx, x86::eax);
                a.je(end);
                a.inc(x86::eax);
                a.cmp(x86::eax, 31);
                a.jbe(loop);
                a.bind(end);
            };
            Expect("match inside loop", { 0, 0, 17, 0 }, 0, search, { { 17, 0, 17, 0 }, 0x44, AllFlags });
            Expect("search exhausted", { 0, 0, 37, 0 }, 0, search, { { 32, 0, 37, 0 }, 0, AllFlags });
            Expect("indexed search wraps before relocation", { 0x40000000, 0, 7, 0 }, 4, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 4), 5);
                a.mov(x86::dword_ptr(Buffer + 8), 6);
                a.mov(x86::dword_ptr(Buffer + 12), 7);
                const auto loop = a.new_label();
                const auto end = a.new_label();
                a.bind(loop);
                a.cmp(x86::ecx, x86::ptr_abs(Buffer, x86::eax, 2, 4));
                a.je(end);
                a.inc(x86::eax);
                a.cmp(x86::eax, 0x40000004);
                a.jb(loop);
                a.bind(end);
            }, { { 0x40000003, 0, 7, 0 }, 0x44, AllFlags, 4 });
            Expect("signed loop", { 0xffffffc0, 0, 0, 0 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.inc(x86::ebx);
                a.inc(x86::eax);
                a.cmp(x86::eax, 0);
                a.jl(loop);
            }, { { 0, 64, 0, 0 }, 0x44, AllFlags });
            Expect("unsigned loop", { 0x7ffffff0, 0, 0, 0x80000010 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.inc(x86::ebx);
                a.add(x86::eax, 3);
                a.cmp(x86::eax, x86::edx);
                a.jb(loop);
            }, { { 0x80000011, 11, 0, 0x80000010 }, 0, AllFlags });
            Expect("word limit in memory", { 0x7fff7ff0, 0, 0, 0 }, 0x7fff, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.add(x86::ebx, 1);
                a.inc(x86::eax);
                a.cmp(x86::ax, x86::word_ptr(Buffer));
                a.jl(loop);
            }, { { 0x7fff7fff, 15, 0, 0 }, 0x44, AllFlags, 0x7fff });
            Expect("overshoot memory limit", { 0, 0, 0, 0 }, 32, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.add(x86::eax, 3);
                a.cmp(x86::dword_ptr(Buffer), x86::eax);
                a.ja(loop);
            }, { { 33, 0, 0, 0 }, 0x95, AllFlags, 32 });
            Expect("negative immediate loop", { 0xffffff00, 0, 0, 0 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.inc(x86::eax);
                a.cmp(x86::eax, -1);
                a.jne(loop);
            }, { { 0xffffffff, 0, 0, 0 }, 0x44, AllFlags });
        });

        const TestCase ScheduledLoops("Linked loop conditions survive moves without losing exit flags", []
        {
            Expect("countdown with store", { 32, 0, 0, 0 }, 1, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.stc();
                a.bind(loop);
                a.dec(x86::eax);
                a.lea(x86::ebx, x86::ptr(x86::ebx, 2));
                a.mov(x86::dword_ptr(Buffer), x86::eax);
                a.jnz(loop);
            }, { { 0, 64, 0, 0 }, 0x45, AllFlags });
            Expect("move after compare", { 0x10000, 0, 0, 0 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.add(x86::eax, 3);
                a.cmp(x86::eax, 0x10010);
                a.mov(x86::ebx, x86::eax);
                a.jb(loop);
            }, { { 0x10012, 0x10012, 0, 0 }, 0, AllFlags });
            Expect("overwrite comparison input", { 0, 0, 5, 0 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.add(x86::eax, 1);
                a.cmp(x86::eax, x86::ecx);
                a.mov(x86::cl, x86::al);
                a.jb(loop);
            }, { { 2, 0, 2, 0 }, 0, AllFlags });
        });

        const TestCase RegisterTestLoops("Register test loops use the selected byte or word and expose the exit flags", []
        {
            Expect("high byte loop", { 0x1234fc56, 0, 0, 0 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.inc(x86::ebx);
                a.add(x86::eax, 256);
                a.test(x86::ah, x86::ah);
                a.jnz(loop);
            }, { { 0x12350056, 4, 0, 0 }, 0x44, AllFlags });
            Expect("word loop", { 0x1234fffc, 0, 0, 0 }, 0, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.inc(x86::eax);
                a.test(x86::ax, x86::ax);
                a.jnz(loop);
            }, { { 0x12350000, 0, 0, 0 }, 0x44, AllFlags });
            Expect("string loop", { Buffer, 0x11223344, 0, 0 }, 0x00ff0180, [](x86::Assembler& a)
            {
                const auto loop = a.new_label();
                a.bind(loop);
                a.mov(x86::bl, x86::byte_ptr(x86::eax));
                a.inc(x86::eax);
                a.test(x86::bl, x86::bl);
                a.jnz(loop);
            }, { { Buffer + 4, 0x11223300, 0, 0 }, 0x44, AllFlags, 0x00ff0180 });
        });

        const TestCase Bits("BT, BTS, BTR, BTC, BSF, BSR and BSWAP leave i386 results and flags", []
        {
            Expect("bt eax, 5", { 0x20, 0, 0, 0 }, 0, [](A& a)
            {
                a.bt(x86::eax, 5);
            }, { { 0x20, 0, 0, 0 }, 1, Carry, 0 });
            Expect("bts ecx, edx", { 0, 0, 0, 35 }, 0, [](A& a)
            {
                a.bts(x86::ecx, x86::edx);
            }, { { 0, 0, 8, 0x23 }, 0, Carry, 0 });
            Expect("btr cx, 15", { 0, 0, 0xFFFF8001, 0 }, 0, [](A& a)
            {
                a.btr(x86::cx, 15);
            }, { { 0, 0, 0xFFFF0001, 0 }, 1, Carry, 0 });
            Expect("btc [mem], edx", { 0, Buffer, 0, 33 }, 0x1, [](A& a)
            {
                a.btc(x86::dword_ptr(x86::ebx, -4), x86::edx);
            }, { { 0, Buffer, 0, 0x21 }, 0, Carry, 3 });
            Expect("bt [mem], -1", { 0, Buffer + 4, 0, 0xFFFFFFFF }, 0x80000000, [](A& a)
            {
                a.bt(x86::dword_ptr(x86::ebx), x86::edx);
            }, { { 0, Buffer + 4, 0, 0xFFFFFFFF }, 1, Carry, 0x80000000 });
            Expect("bsf eax, ecx", { 0x1234, 0, 0x00F00000, 0 }, 0, [](A& a)
            {
                a.bsf(x86::eax, x86::ecx);
            }, { { 0x14, 0, 0xF00000, 0 }, 0, Zero, 0 });
            Expect("bsr eax, ecx", { 0x1234, 0, 0x00F00000, 0 }, 0, [](A& a)
            {
                a.bsr(x86::eax, x86::ecx);
            }, { { 0x17, 0, 0xF00000, 0 }, 0, Zero, 0 });
            Expect("bsf eax, zero", { 0x1234, 0, 0, 0 }, 0, [](A& a)
            {
                a.bsf(x86::eax, x86::ecx);
            }, { { 0x1234, 0, 0, 0 }, 0x40, Zero, 0 });
            Expect("bsr dx, cx", { 0, 0, 0x8000, 0xFFFF0000 }, 0, [](A& a)
            {
                a.bsr(x86::dx, x86::cx);
            }, { { 0, 0, 0x8000, 0xFFFF000F }, 0, Zero, 0 });
            Expect("bswap edx", { 0, 0, 0, 0x11223344 }, 0, [](A& a)
            {
                a.bswap(x86::edx);
            }, { { 0, 0, 0, 0x44332211 }, 0, 0, 0 });
        });

        /// PF may cross a block link before a condition or a flags transfer reads it.
        const TestCase DeferredParity("Parity survives branch, stack and flags transfers", []
        {
            Expect("zero, sign and parity are independent", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.push(0xc2);
                a.popfd();
                a.setz(x86::bl);
                a.sets(x86::bh);
                a.setnp(x86::dl);
                a.lahf();
            }, { { 0xc200, 0x101, 0, 1 }, 0xc0, AllFlags });
            Expect("nonzero imported flags through signed conditions", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.push(0x886);
                a.popfd();
                a.setg(x86::bl);
                a.setl(x86::bh);
                a.setp(x86::cl);
                a.sets(x86::dl);
            }, { { 0, 1, 1, 1 }, 0x884, AllFlags });
            Expect("negative byte through test and signed branch", { 0x8100, 0, 0, 0 }, 0, [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::ah, x86::ah);
                a.jle(done);
                a.mov(x86::ecx, 1);
                a.bind(done);
                a.setp(x86::bl);
                a.setnz(x86::dl);
            }, { { 0x8100, 1, 0, 1 }, 0x84, AllFlags });
            Expect("even low byte across a link", { 0x103, 0, 0, 0 }, 0, [](A& a)
            {
                const auto taken = a.new_label();
                a.test(x86::eax, x86::eax);
                a.jnz(taken);
                a.mov(x86::ecx, 1);
                a.bind(taken);
                a.setp(x86::bl);
                a.pushfd();
                a.test(x86::ebx, x86::ebx);
                a.setnp(x86::dl);
                a.popfd();
                a.setp(x86::dh);
            }, { { 0x103, 1, 0, 0x101 }, 0x04, AllFlags });
        });

        const TestCase BorrowMask("Self-subtraction broadcasts borrow and preserves mask flags and partial registers", []
        {
            const auto choose = [](A& a)
            {
                a.neg(x86::eax);
                a.sbb(x86::eax, x86::eax);
                a.and_(x86::eax, x86::ebx);
            };
            Expect("nonzero mask", { 0x80000000, 0x80000003, 0, 0 }, 0, choose, { { 0x80000003, 0x80000003, 0, 0 }, 0x84, AllFlags });
            Expect("zero mask", { 0, 5, 0, 0 }, 0, choose, { { 0, 5, 0, 0 }, 0x44, AllFlags });
            Expect("high byte and borrow", { 0x12345678, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::ah, x86::ah);
            }, { { 0x1234ff78, 0, 0, 0 }, 0x95, AllFlags | 0x10 });
            Expect("borrow clear", { 1, 0, 0, 0 }, 0, [](A& a)
            {
                a.clc();
                a.sbb(x86::eax, x86::eax);
            }, { { 0, 0, 0, 0 }, 0x44, AllFlags | 0x10 });
            Expect("partial mask", { 0x12345678, 3, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::ebx, 4);
                a.sbb(x86::al, x86::al);
                a.test(x86::eax, x86::eax);
            }, { { 0x123456ff, 3, 0, 0 }, 4, AllFlags });
        });

        const TestCase NativeSelections("Comparisons feed SETcc and CMOVcc without losing observable flags", []
        {
            Expect("clear and set a signed comparison", { 3, 7, 0, 0xffffffff }, 0, [](A& a)
            {
                a.xor_(x86::edx, x86::edx);
                a.cmp(x86::eax, x86::ebx);
                a.setl(x86::dl);
            }, { { 3, 7, 0, 1 }, 0x95, AllFlags });
            Expect("comparison reads cleared high byte", { 0xffffffff, 1, 0, 0 }, 0, [](A& a)
            {
                a.xor_(x86::eax, x86::eax);
                a.cmp(x86::ah, x86::bl);
                a.setb(x86::al);
            }, { { 1, 1, 0, 0 }, 0x95, AllFlags });
            Expect("high byte result after clear", { 0xffffffff, 0, 0, 0 }, 0, [](A& a)
            {
                a.xor_(x86::eax, x86::eax);
                a.test(x86::ebx, x86::ebx);
                a.setz(x86::ah);
            }, { { 0x100, 0, 0, 0 }, 0x44, AllFlags });
            Expect("clear and set from parity", { 0xffffffff, 7, 0, 0 }, 0, [](A& a)
            {
                a.xor_(x86::eax, x86::eax);
                a.test(x86::bl, 7);
                a.setnp(x86::al);
            }, { { 1, 7, 0, 0 }, 0, AllFlags });
            Expect("stack load between comparison and selection", { 7, 3, 0, 0 }, 0, [](A& a)
            {
                a.push(x86::ebx);
                a.cmp(x86::eax, 6);
                a.mov(x86::edx, x86::dword_ptr(x86::esp));
                a.cmova(x86::eax, x86::dword_ptr(x86::esp));
                a.pop(x86::ecx);
            }, { { 3, 3, 3, 3 }, 0, AllFlags });
            Expect("replace the tested byte before SETcc", { 0x100, 0, 0, 0 }, 0, [](A& a)
            {
                a.test(x86::ah, 1);
                a.mov(x86::eax, 0);
                a.setnz(x86::bl);
                a.movzx(x86::ebx, x86::bl);
                a.add(x86::eax, x86::ebx);
            }, { { 1, 1, 0, 0 }, 0, AllFlags });
            Expect("stack minimum", { 7, 3, 0, 0 }, 0, [](A& a)
            {
                a.push(x86::ebx);
                a.cmp(x86::eax, x86::dword_ptr(x86::esp));
                a.cmovg(x86::eax, x86::dword_ptr(x86::esp));
                a.pop(x86::ecx);
            }, { { 3, 3, 3, 0 }, 0, AllFlags });
            Expect("distinct stack slots", { 7, 3, 1, 0 }, 0, [](A& a)
            {
                a.push(x86::ebx);
                a.push(x86::ecx);
                a.cmp(x86::eax, x86::dword_ptr(x86::esp));
                a.cmova(x86::eax, x86::dword_ptr(x86::esp, 4));
                a.pop(x86::ecx);
                a.pop(x86::ebx);
            }, { { 3, 3, 1, 0 }, 4, AllFlags });
            Expect("word compare and dword select", { 7, 0x12340004, 0, 0 }, 0, [](A& a)
            {
                a.push(x86::ebx);
                a.cmp(x86::ax, x86::word_ptr(x86::esp));
                a.cmova(x86::eax, x86::dword_ptr(x86::esp));
                a.pop(x86::ecx);
            }, { { 0x12340004, 0x12340004, 0x12340004, 0 }, 4, AllFlags });
            Expect("signed high byte selection", { 0x8001, 0x1ff, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::ah, x86::bh);
                a.setl(x86::dl);
                a.movzx(x86::edx, x86::dl);
            }, { { 0x8001, 0x1ff, 0, 1 }, 0x800, AllFlags });
            Expect("byte compare ignores upper bits", { 0x12340000, 0xff00, 7, 0 }, 0, [](A& a)
            {
                a.cmp(x86::al, x86::bl);
                a.cmove(x86::edx, x86::ecx);
            }, { { 0x12340000, 0xff00, 7, 7 }, 0x44, AllFlags });
            Expect("extended high byte", { 0x80000000, 0x12345678, 1, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, x86::ecx);
                a.setl(x86::bh);
                a.movzx(x86::ebx, x86::bh);
            }, { { 0x80000000, 1, 1, 0 }, 0x804, AllFlags });
            Expect("separate result", { 0, 0x12345678, 1, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, x86::ecx);
                a.setb(x86::bl);
                a.movzx(x86::edx, x86::bl);
            }, { { 0, 0x12345601, 1, 1 }, 0x85, AllFlags });
        });

        const TestCase SingleFlag("A single carry or overflow survives until its consumer", []
        {
            Expect("sub with only borrow live", { 0, 0, 1, 0 }, 0, [](A& a)
            {
                a.sub(x86::eax, x86::ecx);
                a.setb(x86::bl);
                a.test(x86::ebx, x86::ebx);
            }, { { 0xffffffff, 1, 1, 0 }, 0, AllFlags });
            Expect("sbb without borrow out", { 7, 0, 1, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::eax, x86::ecx);
                a.setb(x86::bl);
                a.test(x86::ebx, x86::ebx);
            }, { { 5, 0, 1, 0 }, 0x44, AllFlags });
            Expect("dec with only overflow live", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.dec(x86::eax);
                a.seto(x86::bl);
                a.test(x86::ebx, x86::ebx);
            }, { { 0x7fffffff, 1, 0, 0 }, 0, AllFlags });
        });

        const TestCase ConditionalAssignments("A short branch can select a register and keep flags observed at the join", []
        {
            Expect("signed select and overwrite", { 3, 7, 0, 0 }, 0, [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::eax, x86::eax);
                a.jle(done);
                a.mov(x86::ebx, x86::eax);
                a.bind(done);
                a.add(x86::ebx, 2);
            }, { { 3, 5, 0, 0 }, 4, AllFlags });
            Expect("bit test skips copy before add", { 0, 7, 0, 0 }, 0, [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::ah, 4);
                a.jz(done);
                a.mov(x86::ebx, x86::eax);
                a.bind(done);
                a.add(x86::ebx, 2);
            }, { { 0, 9, 0, 0 }, 4, AllFlags });
            Expect("carry survives conditional assignment", { 0, 7, 0, 0 }, 0, [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::eax, 1);
                a.jb(done);
                a.mov(x86::ebx, 123);
                a.bind(done);
                a.setb(x86::dl);
            }, { { 0, 7, 0, 1 }, 0x95, AllFlags | 16 });
        });

        const TestCase ConditionalArithmetic("A guarded sum or increment can discard only unobserved flags", []
        {
            Expect("add, increment and skip clear", { 3, 7, 0, 0 }, 0, [](A& a)
            {
                const auto first = a.new_label();
                const auto second = a.new_label();
                const auto third = a.new_label();
                a.test(x86::al, 2);
                a.jz(first);
                a.add(x86::ebx, x86::eax);
                a.bind(first);
                a.cmp(x86::ebx, 9);
                a.jbe(second);
                a.inc(x86::ebx);
                a.bind(second);
                a.cmp(x86::ebx, 11);
                a.je(third);
                a.xor_(x86::ebx, x86::ebx);
                a.bind(third);
                a.add(x86::ebx, 1);
            }, { { 3, 12, 0, 0 }, 4, AllFlags });
            Expect("skipped addition retains borrow", { 0, 9, 0, 0 }, 0, [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::eax, 1);
                a.jb(done);
                a.add(x86::ebx, 3);
                a.bind(done);
                a.adc(x86::ebx, 1);
            }, { { 0, 11, 0, 0 }, 0, AllFlags });
        });

        const TestCase ConditionalMemory("Skipped memory operations leave the destination and cached addresses alone", []
        {
            Expect("skip null load before accumulator update", { 5, 0, Buffer, 0 }, 9, [](A& a)
            {
                const auto done = a.new_label();
                a.test(x86::ebx, x86::ebx);
                a.jz(done);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.bind(done);
                a.add(x86::eax, x86::dword_ptr(x86::ecx));
            }, { { 14, 0, Buffer, 0 }, 0, AllFlags, 9 });
            Expect("skip global store before global load", { 17, 0, 0, 0 }, 9, [](A& a)
            {
                const auto done = a.new_label();
                a.cmp(x86::eax, 17);
                a.je(done);
                a.mov(x86::dword_ptr(Buffer), x86::eax);
                a.bind(done);
                a.mov(x86::ebx, x86::dword_ptr(Buffer));
            }, { { 17, 9, 0, 0 }, 0x44, AllFlags, 9 });
            Expect("unordered comparison skips scalar store", { 0x7fc00000, Buffer, 0, 0 }, 9, [](A& a)
            {
                const auto done = a.new_label();
                a.movd(x86::xmm0, x86::eax);
                a.ucomiss(x86::xmm0, x86::xmm0);
                a.jbe(done);
                a.movss(x86::dword_ptr(x86::ebx), x86::xmm0);
                a.bind(done);
                a.add(x86::edx, x86::dword_ptr(x86::ebx));
            }, { { 0x7fc00000, Buffer, 0, 9 }, 4, AllFlags, 9 });
        });

        const TestCase Conditions("Conditions read the flags as the i386 does", []
        {
            // SETcc for each condition after a CMP, into the bytes of EBX and EDX.
            const auto all = [](A& a)
            {
                a.cmp(x86::eax, x86::ecx);
                a.setb(x86::bl);
                a.setbe(x86::bh);
                a.seta(x86::dl);
                a.setl(x86::dh);
                a.shl(x86::ebx, 16);
                a.shl(x86::edx, 16);
                a.cmp(x86::eax, x86::ecx);
                a.setle(x86::bl);
                a.setg(x86::bh);
                a.setp(x86::dl);
                a.seto(x86::dh);
            };
            Expect("setcc 1 < 2", { 1, 0, 2, 0 }, 0, all, { { 1, 0x1010001, 2, 0x1000001 }, 0x85, AllFlags, 0 });
            Expect("setcc -1 < 1", { 0xFFFFFFFF, 0, 1, 0 }, 0, all, { { 0xFFFFFFFF, 1, 1, 0x1010000 }, 0x80, AllFlags, 0 });
            Expect("setcc 5 = 5", { 5, 0, 5, 0 }, 0, all, { { 5, 0x1000001, 5, 1 }, 0x44, AllFlags, 0 });
            Expect("setcc min - 1", { 0x80000000, 0, 1, 0 }, 0, all, { { 0x80000000, 1, 1, 0x1010101 }, 0x804, AllFlags, 0 });
            Expect("cmovbe and cmova", { 1, 0, 2, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, 0x11);
                a.mov(x86::edx, 0x22);
                a.cmp(x86::eax, x86::ecx);
                a.cmovbe(x86::ebx, x86::ecx);
                a.cmova(x86::edx, x86::ecx);
            }, { { 1, 2, 2, 0x22 }, 0x85, AllFlags, 0 });
            Expect("cmovnp from memory", { 3, Buffer, 0, 0 }, 0x44, [](A& a)
            {
                a.add(x86::eax, 0);
                a.cmovnp(x86::ecx, x86::dword_ptr(x86::ebx));
                a.cmovp(x86::edx, x86::dword_ptr(x86::ebx));
            }, { { 3, Buffer, 0, 0x44 }, 4, AllFlags, 0x44 });
            // Branches on a subtraction's carry, which ends the block.
            Expect("jbe and ja", { 1, 0, 2, 0 }, 0, [](A& a)
            {
                asmjit::Label below = a.new_label();
                asmjit::Label done = a.new_label();
                a.cmp(x86::eax, x86::ecx);
                a.jbe(below);
                a.mov(x86::ebx, 1);
                a.jmp(done);
                a.bind(below);
                a.mov(x86::ebx, 2);
                a.cmp(x86::ecx, x86::eax);
                a.ja(done);
                a.mov(x86::ebx, 3);
                a.bind(done);
            }, { { 1, 2, 2, 0 }, 0, AllFlags, 0 });
            // SBB after SBB from the carry a block starts with: the first's borrow, which
            // the second overwrites, is still the second's carry.
            for (const bool carry : { false, true })
            {
                Expect(carry ? "stc; sbb; sbb" : "clc; sbb; sbb", { 5, 7, 1, 0 }, 0, [carry](A& a)
                {
                    asmjit::Label next = a.new_label();
                    carry ? a.stc() : a.clc();
                    a.jmp(next);
                    a.bind(next);
                    a.sbb(x86::eax, x86::ebx);
                    a.sbb(x86::eax, x86::ecx);
                }, { { carry ? 0xFFFFFFFBu : 0xFFFFFFFCu, 7, 1, 0 }, carry ? 0x80u : 0x84u, AllFlags, 0 });
                Expect(carry ? "stc; sbb eax, eax; sbb eax, -1" : "clc; sbb eax, eax; sbb eax, -1", { 5, 0, 0, 0 }, 0, [carry](A& a)
                {
                    asmjit::Label next = a.new_label();
                    carry ? a.stc() : a.clc();
                    a.jmp(next);
                    a.bind(next);
                    a.sbb(x86::eax, x86::eax);
                    a.sbb(x86::eax, -1);
                }, { { carry ? 0xFFFFFFFFu : 1u, 0, 0, 0 }, Carry, Carry | Zero, 0 });
            }
            Expect("add then adc with signed overflow", { 0xffffffff, 0x7fffffff, 0, 0 }, 0, [](A& a)
            {
                a.add(x86::eax, 1);
                a.adc(x86::ebx, x86::ecx);
            }, { { 0, 0x80000000, 0, 0 }, 0x884, AllFlags });
            Expect("sub then sbb from memory", { 0, 0x80000000, 0, 0 }, 0, [](A& a)
            {
                a.sub(x86::eax, 1);
                a.sbb(x86::ebx, x86::dword_ptr(Buffer));
            }, { { 0xffffffff, 0x7fffffff, 0, 0 }, 0x804, AllFlags });
            for (const bool borrow : { false, true })
            {
                Expect(borrow ? "negative step" : "positive step", { 3, 0, borrow ? 4u : 3u, 0 }, 0, [](A& a)
                {
                    a.cmp(x86::eax, x86::ecx);
                    a.sbb(x86::edx, x86::edx);
                    a.sbb(x86::edx, -1);
                    a.test(x86::edx, x86::edx);
                }, { { 3, 0, borrow ? 4u : 3u, borrow ? 0xffffffffu : 1u }, borrow ? 0x84u : 0u, AllFlags });
            }
            // ADC on CMP's borrow, then SBB on ADC's carry: neither's flags are kept.
            Expect("cmp; adc; sbb, borrow", { 0x10, 2, 1, 2 }, 0, [](A& a)
            {
                a.cmp(x86::ecx, x86::edx);
                a.adc(x86::eax, 0xBA);
                a.sbb(x86::ebx, x86::edx);
            }, { { 0xCB, 0, 1, 2 }, 0x44, AllFlags, 0 });
            Expect("cmp; adc; sbb, carry", { 0xFFFFFF50, 2, 3, 2 }, 0, [](A& a)
            {
                a.cmp(x86::ecx, x86::edx);
                a.adc(x86::eax, 0xBA);
                a.sbb(x86::ebx, x86::edx);
            }, { { 0xA, 0xFFFFFFFF, 3, 2 }, 0x85, AllFlags, 0 });
            // SBB's operand a SETcc whose CMP is computed late: SBB's carry, ADC's, still in
            // CF after.
            Expect("cmp; setbe; add; cmp; adc; sbb", { 0x100, 0x10, 5, 0 }, 0, [](A& a)
            {
                a.cmp(x86::ecx, x86::ebx);
                a.setbe(x86::dl);
                a.movzx(x86::edx, x86::dl);
                a.add(x86::eax, x86::edx);
                a.cmp(x86::ebx, x86::ecx);
                a.adc(x86::eax, 0xF8);
                a.sbb(x86::ebx, x86::edx);
            }, { { 0x1F9, 0xF, 5, 1 }, 0x04, AllFlags, 0 });
            // ADD on memory whose carry ADC takes: the ADD done there, its CF held from it.
            Expect("add [m], ecx; adc eax, edx", { 5, 0, 0x20, 1 }, 0xFFFFFFF0, [](A& a)
            {
                a.add(x86::dword_ptr(Buffer), x86::ecx);
                a.adc(x86::eax, x86::edx);
            }, { { 7, 0, 0x20, 1 }, 0, AllFlags, 0x10 });
            // DEC of a SUB's value, computed at the DEC: CF still ADD's, from before the SUB.
            Expect("sub; add; dec", { 0xFFFFFFFE, 0, 10, 3 }, 0, [](A& a)
            {
                a.sub(x86::ecx, x86::edx);
                a.add(x86::eax, 4);
                a.dec(x86::ecx);
            }, { { 2, 0, 6, 3 }, 0x05, AllFlags, 0 });
            // TEST's OF is the constant zero, as its CF is: JLE on it is still LE.
            for (const std::uint32_t value : { 0u, 5u, 0x80000000u })
            {
                Expect("test; jle", { value, 0, 0, 0 }, 0, [](A& a)
                {
                    asmjit::Label taken = a.new_label();
                    a.test(x86::eax, x86::eax);
                    a.jle(taken);
                    a.mov(x86::ebx, 1);
                    a.bind(taken);
                }, { { value, value == 5 ? 1u : 0u, 0, 0 }, 0, Carry | 0x800, 0 });
            }
            Expect("sahf replaces carry and preserves overflow", { 0x1100, 0x7fffffff, 0, 0 }, 0, [](A& a)
            {
                a.add(x86::ebx, 1);
                a.sahf();
                a.seto(x86::cl);
                a.setb(x86::dl);
            }, { { 0x1100, 0x80000000, 1, 1 }, 0x811, AllFlags | 16 });
            Expect("popfd restores overflow and clears carry", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.sub(x86::eax, 1);
                a.pushfd();
                a.xor_(x86::ebx, x86::ebx);
                a.stc();
                a.popfd();
                a.seto(x86::cl);
                a.setb(x86::dl);
            }, { { 0x7fffffff, 0, 1, 0 }, 0x814, AllFlags | 16 });
            Expect("lahf and sahf", { 0xC500, 0, 0, 0 }, 0, [](A& a)
            {
                a.sahf();
                a.mov(x86::eax, 0);
                a.lahf();
            }, { { 0xC700, 0, 0, 0 }, 0xC5, AllFlags, 0 });
        });

        /// Address inputs may overlap the output or refer to an unaligned stack slot.
        const TestCase AddressOperands("Loads and LEA consume the old base before writing the destination", []
        {
            Expect("large wrapping field offsets", { 0xfffffff8, 0, 0, 0 }, 0, [](A& a)
            {
                a.lea(x86::eax, x86::ptr(x86::eax, 0x21008));
                a.lea(x86::ebx, x86::ptr(x86::eax, -0x29000));
                a.lea(x86::ecx, x86::ptr(x86::ebx, INT32_MIN));
                a.lea(x86::edx, x86::ptr(x86::ecx, 0x8000));
            }, { { 0x21000, 0xffff8000, 0x7fff8000, 0x80000000 }, 0, 0 });
            Expect("fields after a partial base write", { Buffer - 16, 0, 0, 0 }, 7, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 4), 11);
                a.mov(x86::ebx, x86::dword_ptr(x86::eax, 16));
                a.mov(x86::ecx, x86::dword_ptr(x86::eax, 20));
                a.add(x86::al, 4);
                a.mov(x86::edx, x86::dword_ptr(x86::eax, 16));
            }, { { Buffer - 12, 7, 11, 11 }, 0, 0, 7 });
            Expect("a skipped load cannot establish a field base", { Buffer - 8, 0, 0, 0 }, 19, [](A& a)
            {
                const auto skip = a.new_label();
                a.test(x86::ebx, x86::ebx);
                a.jz(skip);
                a.mov(x86::ecx, x86::dword_ptr(x86::eax, 4));
                a.bind(skip);
                a.mov(x86::edx, x86::dword_ptr(x86::eax, 8));
                a.xor_(x86::ecx, x86::ecx);
            }, { { Buffer - 8, 0, 0, 19 }, 0x44, AllFlags, 19 });
            Expect("field address wraps before relocation", { Buffer - 0x12345678u, 0, 0, 0 }, 0x1234abcd, [](A& a)
            {
                a.mov(x86::eax, x86::dword_ptr(x86::eax, 0x12345678));
            }, { { 0x1234abcd, 0, 0, 0 }, 0, 0, 0x1234abcd });
            Expect("load and update the same indexed field", { Buffer - 16, 0, 3, 0 }, 0xff010203, [](A& a)
            {
                const auto field = x86::dword_ptr(x86::eax, x86::ecx, 2, 4);
                a.mov(x86::ebx, field);
                a.and_(x86::ebx, 0xffffff);
                a.or_(x86::ebx, 0x10000000);
                a.mov(field, x86::ebx);
            }, { { Buffer - 16, 0x10010203, 3, 0 }, 4, AllFlags, 0x10010203 });
            Expect("address calculation after changing the index", { Buffer - 16, 0, 3, 0 }, 5, [](A& a)
            {
                const auto field = x86::dword_ptr(x86::eax, x86::ecx, 2, 4);
                a.mov(x86::ebx, field);
                a.add(x86::ecx, x86::ebx);
                a.lea(x86::edx, field);
            }, { { Buffer - 16, 5, 8, Buffer + 20 }, 0, AllFlags, 5 });
            Expect("loaded pointer replaces its own base", { Buffer - 4, 0, 0, 0 }, 7, [](A& a)
            {
                a.mov(x86::eax, x86::dword_ptr(x86::eax, 4));
                a.lea(x86::edx, x86::ptr(x86::eax, 4));
            }, { { 7, 0, 0, 11 }, 0, 0, 7 });
            Expect("indexed XOR consumes the current field", { Buffer, 0, 3, 0 }, 7, [](A& a)
            {
                const auto field = x86::dword_ptr(x86::eax, x86::ecx, 2, -12);
                a.mov(x86::ebx, field);
                a.add(x86::edx, x86::ebx);
                a.xor_(field, x86::edx);
            }, { { Buffer, 7, 3, 7 }, 0x44, AllFlags, 0 });
            Expect("overlapping base and scaled index", { Buffer, 0, 3, 0 }, 0x12345678, [](A& a)
            {
                a.lea(x86::eax, x86::ptr(x86::eax, x86::ecx, 2, -12));
                a.mov(x86::eax, x86::dword_ptr(x86::eax));
                a.push(x86::eax);
                a.movzx(x86::ecx, x86::word_ptr(x86::esp, 1));
                a.movzx(x86::eax, x86::ah);
                a.pop(x86::edx);
            }, { { 0x56, 0, 0x3456, 0x12345678 }, 0, 0, 0x12345678 });
        });

        const TestCase Extensions("Sign and zero extensions follow i386 semantics", []
        {
            Expect("cbw, cwde, cdq", { 0x12345680, 0, 0, 0 }, 0, [](A& a)
            {
                a.cbw();
                a.mov(x86::ecx, x86::eax);
                a.cwde();
                a.cdq();
            }, { { 0xFFFFFF80, 0, 0x1234FF80, 0xFFFFFFFF }, 0, 0, 0 });
            Expect("cwd", { 0x8000, 0, 0, 0x12345678 }, 0, [](A& a)
            {
                a.cwd();
            }, { { 0x8000, 0, 0, 0x1234FFFF }, 0, 0, 0 });
            Expect("byte stores and overlapping signed loads", { 0x126380FF, Buffer, 0xABCDEF42, 0 }, 0, [](A& a)
            {
                a.mov(x86::byte_ptr(x86::ebx), x86::al);
                a.mov(x86::byte_ptr(x86::ebx, 1), x86::ah);
                a.mov(x86::word_ptr(x86::ebx, 2), x86::cx);
                a.movsx(x86::eax, x86::ah);
                a.movsx(x86::ebx, x86::word_ptr(x86::ebx));
                a.mov(x86::dh, x86::cl);
                a.movsx(x86::ecx, x86::ch);
            }, { { 0xFFFFFF80, 0xFFFF80FF, 0xFFFFFFEF, 0x4200 }, 0, 0, 0xEF4280FF });
            Expect("movsx and movzx", { 0, Buffer, 0, 0 }, 0x8081, [](A& a)
            {
                a.movsx(x86::eax, x86::byte_ptr(x86::ebx));
                a.movzx(x86::ecx, x86::word_ptr(x86::ebx));
                a.movsx(x86::dx, x86::al);
            }, { { 0xFFFFFF81, Buffer, 0x8081, 0xFF81 }, 0, 0, 0x8081 });
        });

        const TestCase Atomics("XCHG, XADD and CMPXCHG, locked or not, follow i386 semantics", []
        {
            Expect("xadd eax, ecx", { 5, 0, 7, 0 }, 0, [](A& a)
            {
                a.xadd(x86::eax, x86::ecx);
            }, { { 0xC, 0, 5, 0 }, 4, AllFlags, 0 });
            Expect("lock xadd [mem], ecx", { 0, Buffer, 0xFFFFFFFF, 0 }, 1, [](A& a)
            {
                a.lock().xadd(x86::dword_ptr(x86::ebx), x86::ecx);
            }, { { 0, Buffer, 1, 0 }, 0x45, AllFlags, 0 });
            Expect("cmpxchg ecx, edx, equal", { 3, 0, 3, 9 }, 0, [](A& a)
            {
                a.cmpxchg(x86::ecx, x86::edx);
            }, { { 3, 0, 9, 9 }, 0x44, AllFlags, 0 });
            Expect("cmpxchg ecx, edx, different", { 4, 0, 3, 9 }, 0, [](A& a)
            {
                a.cmpxchg(x86::ecx, x86::edx);
            }, { { 3, 0, 3, 9 }, 0, AllFlags, 0 });
            Expect("lock cmpxchg [mem], equal", { 0x10, Buffer, 0, 0x20 }, 0x10, [](A& a)
            {
                a.lock().cmpxchg(x86::dword_ptr(x86::ebx), x86::edx);
            }, { { 0x10, Buffer, 0, 0x20 }, 0x44, AllFlags, 0x20 });
            Expect("lock cmpxchg byte [mem], different", { 0x11, Buffer, 0, 0x20 }, 0x10, [](A& a)
            {
                a.lock().cmpxchg(x86::byte_ptr(x86::ebx), x86::dl);
            }, { { 0x10, Buffer, 0, 0x20 }, 0, AllFlags, 0x10 });
            Expect("xchg [mem], ecx", { 0, Buffer, 0xAB, 0 }, 0xCD, [](A& a)
            {
                a.xchg(x86::dword_ptr(x86::ebx), x86::ecx);
            }, { { 0, Buffer, 0xCD, 0 }, 0, 0, 0xAB });
            Expect("lock add word [mem]", { 0, Buffer, 0x8000, 0 }, 0x12348000, [](A& a)
            {
                a.lock().add(x86::word_ptr(x86::ebx), x86::cx);
            }, { { 0, Buffer, 0x8000, 0 }, 0x845, AllFlags, 0x12340000 });
            Expect("lock dec [mem]", { 0, Buffer, 0, 0 }, 1, [](A& a)
            {
                a.stc();
                a.lock().dec(x86::dword_ptr(x86::ebx));
            }, { { 0, Buffer, 0, 0 }, 0x45, AllFlags, 0 });
            Expect("lock bts [mem], 31", { 0, Buffer, 0, 0 }, 0x80000000, [](A& a)
            {
                a.lock().bts(x86::dword_ptr(x86::ebx), 31);
            }, { { 0, Buffer, 0, 0 }, 1, Carry, 0x80000000 });
        });

        const TestCase Strings("String instructions compare, scan and copy as the i386 does, in either direction", []
        {
            Expect("repe cmpsb", { 0, 0, 4, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer + 0x10);
                a.mov(x86::dword_ptr(Buffer + 0x10), 0x44FF2211);
                a.rep().cmpsb();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer + 3, 1, Buffer + 0x13 }, 1, AllFlags, 0x44332211 });
            Expect("zero count keeps flags without loading", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::esi, 0);
                a.mov(x86::edi, 0);
                a.cmp(x86::eax, 1);
                a.rep().cmpsb();
            }, { {}, 0x95, AllFlags | 16 });
            Expect("backwards REPE stops at the first difference", { 0, 0, 4, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 4), 0x44332111);
                a.mov(x86::esi, Buffer + 3);
                a.mov(x86::edi, Buffer + 7);
                a.std();
                a.rep().cmpsb();
                a.cld();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer, 1, Buffer + 4 }, 0, AllFlags | 16, 0x44332211 });
            Expect("REPNE match on the final byte", { 0x44, 0, 4, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::edi, Buffer);
                a.repne().scasb();
                a.mov(x86::edx, x86::edi);
            }, { { 0x44, 0, 0, Buffer + 4 }, 0x44, AllFlags | 16, 0x44332211 });
            Expect("repne scasw", { 0x3344, 0, 8, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 4), 0x88776655);
                a.mov(x86::edi, Buffer);
                a.repne().scasw();
                a.mov(x86::edx, x86::edi);
            }, { { 0x3344, 0, 0, Buffer + 0x10 }, 4, AllFlags, 0x44332211 });
            Expect("std; rep movsb", { 0, 0, 3, 0 }, 0x00332211, [](A& a)
            {
                a.std();
                a.mov(x86::esi, Buffer + 2);
                a.mov(x86::edi, Buffer + 3);
                a.rep().movsb();
                a.cld();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer - 1, 0, Buffer }, 0, 0, 0x33221111 });
            Expect("constant copy across a page", { 0, 0, 0, 0 }, 0x12345678, [](A& a)
            {
                constexpr auto destination = Buffer + 0xD80;
                a.mov(x86::dword_ptr(Buffer + 268), 17);
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, destination);
                a.mov(x86::ecx, 68);
                a.rep().movsd();
                a.mov(x86::eax, x86::dword_ptr(destination));
                a.mov(x86::ebx, x86::dword_ptr(x86::edi, -4));
                a.mov(x86::edx, x86::esi);
            }, { { 0x12345678, 17, 0, Buffer + 272 }, 0, 0, 0x12345678 });
            Expect("long forward copy propagates overlapping dwords", {}, 0x12345678, [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer + 4);
                a.mov(x86::ecx, 31);
                a.rep().movsd();
                a.mov(x86::eax, x86::dword_ptr(Buffer + 124));
                a.mov(x86::edx, x86::edi);
            }, { { 0x12345678, 0, 0, Buffer + 128 }, 0, 0, 0x12345678 });
            Expect("fixed dword fill with a twelve-byte tail", { 0x12345678, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 44), 7);
                a.mov(x86::ecx, 11);
                a.mov(x86::edi, Buffer);
                a.rep().stosd();
                a.mov(x86::ebx, x86::dword_ptr(Buffer + 40));
                a.mov(x86::edx, x86::dword_ptr(x86::edi));
            }, { { 0x12345678, 0x12345678, 0, 7 }, 0, 0, 0x12345678 });
            Expect("partial change to a constant fill count", { 5, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::edi, Buffer);
                a.mov(x86::ecx, 16);
                a.dec(x86::cl);
                a.rep().stosd();
                a.mov(x86::edx, x86::edi);
            }, { { 5, 0, 0, Buffer + 60 }, 0, 0, 5 });
            Expect("backward fixed dword fill", { 17, 0, 0, 0 }, 0, [](A& a)
            {
                a.std();
                a.mov(x86::edi, Buffer + 60);
                a.mov(x86::ecx, 16);
                a.rep().stosd();
                a.cld();
                a.mov(x86::edx, x86::edi);
            }, { { 17, 0, 0, Buffer - 4 }, 0, 0, 17 });
            Expect("rep stosw fills 64 bytes", { 0x12345678, 0, 0, 0 }, 0, [](A& a)
            {
                a.mov(x86::edi, Buffer);
                a.mov(x86::ecx, 32);
                a.rep().stosw();
                a.mov(x86::ebx, x86::dword_ptr(Buffer + 60));
                a.mov(x86::edx, x86::edi);
            }, { { 0x12345678, 0x56785678, 0, Buffer + 64 }, 0, 0, 0x56785678 });
            Expect("lodsd and stosw", { 0, 0, 0, 0 }, 0x11223344, [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.lodsd();
                a.mov(x86::edi, Buffer + 1);
                a.stosw();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0x11223344, Buffer + 4, 0, Buffer + 3 }, 0, 0, 0x11334444 });
        });
    }
}
