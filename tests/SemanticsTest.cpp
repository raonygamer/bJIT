#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <asmjit/x86.h>

#include <cstdint>
#include <functional>
#include <print>
#include <string_view>
#include <vector>

// i386 instructions and the flags they leave, case by case: each runs as a program of its
// own, from registers it sets, and the registers and flags it ends with are compared with
// what an i386 leaves. On amd64 hosts the instructions run as they are, on others as the
// translation implements them.
namespace bjit::tests
{
    namespace
    {
        namespace x86 = asmjit::x86;

        // The flags an instruction defines: CF, PF, ZF, SF and OF. AF is not kept.
        constexpr std::uint32_t AllFlags = 0x8C5;
        constexpr std::uint32_t CarryOverflow = 0x801;
        constexpr std::uint32_t Carry = 0x001;
        constexpr std::uint32_t Zero = 0x040;
        // But OF, which shifts by more than one leave undefined.
        constexpr std::uint32_t ShiftFlags = 0x0C5;
        // Where the cases' memory is: .data, past what the image puts there.
        constexpr Address Buffer = SyntheticXBE::DataAddress + 0x100;

        struct Registers
        {
            std::uint32_t EAX;
            std::uint32_t EBX;
            std::uint32_t ECX;
            std::uint32_t EDX;
        };

        struct Expected
        {
            Registers Out;
            // The flags, and those of them compared.
            std::uint32_t Flags;
            std::uint32_t FlagMask;
            // The dword at Buffer, where the case writes it.
            std::uint32_t Memory = 0;
        };

        // Runs code after setting the registers to in; Buffer holds memory first. Compares
        // what it leaves in the registers, ESI holding its flags, and at Buffer.
        void expect(std::string_view name, Registers in, std::uint32_t memory, const std::function<void(x86::Assembler&)>& code, const Expected& expected)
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

            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(bytes)).value()));
            const auto stop = tests::run(recompiler);
            if (!stop)
            {
                std::println(stderr, "{}: {}", name, stop.error().Message);
            }
            else if (stop->Reason != StopReason::ThreadExit)
            {
                std::println(stderr, "{}: stopped for {} at {:#x}, fault {}", name, static_cast<std::uint32_t>(stop->Reason), stop->Registers.EIP, static_cast<std::uint32_t>(stop->Fault));
            }
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            if (!stop)
            {
                return;
            }
            const RegisterState& out = stop->Registers;
            const std::uint32_t stored = load<std::uint32_t>(Buffer);
            const bool matches = out.EAX == expected.Out.EAX && out.EBX == expected.Out.EBX && out.ECX == expected.Out.ECX && out.EDX == expected.Out.EDX && (out.ESI & expected.FlagMask) == (expected.Flags & expected.FlagMask) && stored == expected.Memory;
            if (!matches)
            {
                std::println(stderr, "{}: EAX {:#010x} EBX {:#010x} ECX {:#010x} EDX {:#010x} flags {:#05x} memory {:#010x}", name, out.EAX, out.EBX, out.ECX, out.EDX, out.ESI & expected.FlagMask, stored);
            }
            BJIT_CHECK(matches);
        }

        // Expects a stop at the case's instruction with fault.
        // The code faults with a divide error at its first instruction, the registers as
        // given. With before, which runs first, at the code's first instruction still, the
        // registers as found there.
        void expectFault(std::string_view name, Registers in, const std::function<void(x86::Assembler&)>& code, const std::function<void(x86::Assembler&)>& before = {})
        {
            asmjit::CodeHolder holder;
            holder.init(asmjit::Environment(asmjit::Arch::kX86));
            x86::Assembler a(&holder);
            a.mov(x86::eax, in.EAX);
            a.mov(x86::ebx, in.EBX);
            a.mov(x86::ecx, in.ECX);
            a.mov(x86::edx, in.EDX);
            if (before)
            {
                before(a);
            }
            const std::size_t at = holder.text_section()->buffer().size();
            code(a);
            a.ret();
            const asmjit::CodeBuffer& buffer = holder.text_section()->buffer();
            const std::vector<std::uint8_t> bytes(buffer.data(), buffer.data() + buffer.size());

            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(bytes)).value()));
            const auto stop = tests::run(recompiler);
            const bool kept = before || (stop && stop->Registers.EAX == in.EAX && stop->Registers.EDX == in.EDX);
            const bool matches = stop && stop->Reason == StopReason::Fault && stop->Fault == FaultKind::Arithmetic && stop->Registers.EIP == SyntheticXBE::TextAddress + at && kept;
            if (!matches)
            {
                std::println(stderr, "{}: no divide error at {:#x}", name, SyntheticXBE::TextAddress + at);
            }
            BJIT_CHECK(matches);
        }

        using A = x86::Assembler;

        // Ends the block here, so that the next knows nothing the one before computed.
        void newBlock(A& a)
        {
            const asmjit::Label next = a.new_label();
            a.jmp(next);
            a.bind(next);
        }

        const TestCase s_AddSubtract("ADD, ADC, SUB, SBB, NEG and CMP leave i386 results and flags", []
        {
            expect("add eax, ecx", { 0x7FFFFFFF, 0, 1, 0 }, 0, [](A& a)
            {
                a.add(x86::eax, x86::ecx);
            }, { { 0x80000000, 0, 1, 0 }, 0x884, AllFlags, 0 });
            expect("add al, cl", { 0x123456FF, 0, 1, 0 }, 0, [](A& a)
            {
                a.add(x86::al, x86::cl);
            }, { { 0x12345600, 0, 1, 0 }, 0x45, AllFlags, 0 });
            expect("add ah, ch", { 0x00007000, 0, 0x1000, 0 }, 0, [](A& a)
            {
                a.add(x86::ah, x86::ch);
            }, { { 0x8000, 0, 0x1000, 0 }, 0x880, AllFlags, 0 });
            expect("stc; adc ax, cx", { 0x1234FFFF, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::ax, x86::cx);
            }, { { 0x12340000, 0, 0, 0 }, 0x45, AllFlags, 0 });
            expect("stc; adc al, cl", { 0x7F, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::al, x86::cl);
            }, { { 0x80, 0, 0, 0 }, 0x880, AllFlags, 0 });
            expect("stc; adc eax, ecx", { 0xFFFFFFFF, 0, 0xFFFFFFFF, 0 }, 0, [](A& a)
            {
                a.stc();
                a.adc(x86::eax, x86::ecx);
            }, { { 0xFFFFFFFF, 0, 0xFFFFFFFF, 0 }, 0x85, AllFlags, 0 });
            expect("stc; sbb al, cl", { 0, 0, 1, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::al, x86::cl);
            }, { { 0xFE, 0, 1, 0 }, 0x81, AllFlags, 0 });
            expect("stc; sbb eax, ecx", { 5, 0, 5, 0 }, 0, [](A& a)
            {
                a.stc();
                a.sbb(x86::eax, x86::ecx);
            }, { { 0xFFFFFFFF, 0, 5, 0 }, 0x85, AllFlags, 0 });
            expect("clc; sbb dx, cx", { 0, 0, 0x8000, 0x7FFF }, 0, [](A& a)
            {
                a.clc();
                a.sbb(x86::dx, x86::cx);
            }, { { 0, 0, 0x8000, 0xFFFF }, 0x885, AllFlags, 0 });
            // SBB and ADC of zero: the subtraction or the addition of zero simplified
            // away, CF of the flags of values the block cannot know.
            expect("neg eax; sbb edx, 0", { 1, 0, 0, 5 }, 0, [](A& a)
            {
                newBlock(a);
                a.neg(x86::eax);
                a.sbb(x86::edx, 0);
            }, { { 0xFFFFFFFF, 0, 0, 4 }, 0, AllFlags, 0 });
            expect("cmp eax, ebx; adc ecx, 0", { 1, 2, 0xFFFFFFFF, 0 }, 0, [](A& a)
            {
                newBlock(a);
                a.cmp(x86::eax, x86::ebx);
                a.adc(x86::ecx, 0);
            }, { { 1, 2, 0, 0 }, 0x55, AllFlags, 0 });
            expect("sub eax, ecx", { 0x80000000, 0, 1, 0 }, 0, [](A& a)
            {
                a.sub(x86::eax, x86::ecx);
            }, { { 0x7FFFFFFF, 0, 1, 0 }, 0x804, AllFlags, 0 });
            expect("sub ah, ch", { 0x00001000, 0, 0x2000, 0 }, 0, [](A& a)
            {
                a.sub(x86::ah, x86::ch);
            }, { { 0xF000, 0, 0x2000, 0 }, 0x85, AllFlags, 0 });
            expect("cmp eax, ecx", { 3, 0, 3, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, x86::ecx);
            }, { { 3, 0, 3, 0 }, 0x44, AllFlags, 0 });
            expect("cmp al, 0x80", { 0x7F, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::al, 0x80);
            }, { { 0x7F, 0, 0, 0 }, 0x885, AllFlags, 0 });
            expect("neg eax", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.neg(x86::eax);
            }, { { 0, 0, 0, 0 }, 0x44, AllFlags, 0 });
            expect("neg al", { 0x80, 0, 0, 0 }, 0, [](A& a)
            {
                a.neg(x86::al);
            }, { { 0x80, 0, 0, 0 }, 0x881, AllFlags, 0 });
            expect("sub [mem], ecx", { 0, Buffer, 1, 0 }, 0, [](A& a)
            {
                a.sub(x86::dword_ptr(x86::ebx), x86::ecx);
            }, { { 0, Buffer, 1, 0 }, 0x85, AllFlags, 0xFFFFFFFF });
            expect("add cx, [mem]", { 0, Buffer, 0xFFFF0001, 0 }, 0x8000FFFF, [](A& a)
            {
                a.add(x86::cx, x86::word_ptr(x86::ebx));
            }, { { 0, Buffer, 0xFFFF0000, 0 }, 0x45, AllFlags, 0x8000FFFF });
        });

        const TestCase s_Logic("AND, OR, XOR, TEST, NOT, INC and DEC leave i386 results and flags", []
        {
            expect("and eax, ecx", { 0xF0F0F0F0, 0, 0x0F0F0F0F, 0 }, 0, [](A& a)
            {
                a.and_(x86::eax, x86::ecx);
            }, { { 0, 0, 0xF0F0F0F, 0 }, 0x44, AllFlags, 0 });
            // AF, which they leave undefined, cleared as the processors clear it.
            expect("AF; test eax, eax", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.push(0x10);
                a.popfd();
                a.test(x86::eax, x86::eax);
            }, { { 0, 0, 0, 0 }, 0x44, AllFlags | 0x10, 0 });
            // On memory, each of a width, by a register and by an immediate, their flags
            // left to the ADD after: the memory updated in place.
            expect("dec, add, or, xor, sub, and on memory; add", { 1, 0xF000, 0x22, 0xF }, 0x10, [](A& a)
            {
                a.mov(x86::esi, Buffer - 0x10);
                a.dec(x86::dword_ptr(x86::esi, 0x10));
                a.add(x86::byte_ptr(Buffer + 1), x86::cl);
                a.or_(x86::word_ptr(Buffer + 2), 0x8001);
                a.xor_(x86::dword_ptr(Buffer), x86::ebx);
                a.sub(x86::dword_ptr(x86::esi, 0x10), x86::edx);
                a.and_(x86::byte_ptr(Buffer + 3), 0x0F);
                a.add(x86::eax, x86::ecx);
            }, { { 0x23, 0xF000, 0x22, 0xF }, 0, AllFlags, 0x0001D200 });
            // On memory, their flags read: those of the instruction there, CF kept by DEC
            // and INC.
            // A byte and a word loaded into a register's low bits, stored and tested after:
            // in a block of their own, where nothing stored is forwarded to them.
            expect("mov cl, [m]; mov dx, [m]; stores; test cl", { 0, 0, 0xAABBCC00, 0x11223300 }, 0x00001234, [](A& a)
            {
                asmjit::Label loads = a.new_label();
                asmjit::Label skipped = a.new_label();
                a.jmp(loads);
                a.bind(loads);
                a.mov(x86::cl, x86::byte_ptr(Buffer));
                a.mov(x86::byte_ptr(Buffer + 3), x86::cl);
                a.mov(x86::dx, x86::word_ptr(Buffer));
                a.mov(x86::word_ptr(Buffer + 2), x86::dx);
                a.test(x86::cl, 0x10);
                a.jz(skipped);
                a.mov(x86::eax, 1);
                a.bind(skipped);
            }, { { 1, 0, 0xAABBCC34, 0x11221234 }, 0, AllFlags, 0x12341234 });
            expect("stc; dec [m]", { 0, 0, 0, 0 }, 1, [](A& a)
            {
                a.stc();
                a.dec(x86::dword_ptr(Buffer));
            }, { { 0, 0, 0, 0 }, 0x45, AllFlags, 0 });
            expect("clc; inc byte [m]", { 0, 0, 0, 0 }, 0x7F, [](A& a)
            {
                a.clc();
                a.inc(x86::byte_ptr(Buffer));
            }, { { 0, 0, 0, 0 }, 0x880, AllFlags, 0x80 });
            expect("or word [m], cx", { 0, 0, 1, 0 }, 0x00018000, [](A& a)
            {
                a.or_(x86::word_ptr(Buffer), x86::cx);
            }, { { 0, 0, 1, 0 }, 0x80, AllFlags, 0x00018001 });
            expect("sub [m], ecx", { 0, 0, 7, 0 }, 5, [](A& a)
            {
                a.sub(x86::dword_ptr(Buffer), x86::ecx);
            }, { { 0, 0, 7, 0 }, 0x81, AllFlags, 0xFFFFFFFE });
            // An increment of memory an earlier load read, whose value is read on too: the
            // load stays, and inc reads the memory again.
            expect("mov edx, [m]; inc [m]; mov ebx, edx; xor", { 7, 0, 0, 0 }, 5, [](A& a)
            {
                a.mov(x86::edx, x86::dword_ptr(Buffer));
                a.inc(x86::dword_ptr(Buffer));
                a.mov(x86::ebx, x86::edx);
                a.xor_(x86::eax, x86::eax);
            }, { { 0, 5, 0, 5 }, 0x44, AllFlags, 6 });
            expect("dec [m]; jnz", { 0, 0, 0, 0 }, 3, [](A& a)
            {
                asmjit::Label again = a.new_label();
                a.bind(again);
                a.inc(x86::eax);
                a.dec(x86::dword_ptr(Buffer));
                a.jnz(again);
            }, { { 3, 0, 0, 0 }, 0x44, Zero | 0x04, 0 });
            expect("stc; or ax, cx", { 0x8000, 0, 0x0001, 0 }, 0, [](A& a)
            {
                a.stc();
                a.or_(x86::ax, x86::cx);
            }, { { 0x8001, 0, 1, 0 }, 0x80, AllFlags, 0 });
            expect("xor al, cl", { 0x12345603, 0, 0x01, 0 }, 0, [](A& a)
            {
                a.xor_(x86::al, x86::cl);
            }, { { 0x12345602, 0, 1, 0 }, 0, AllFlags, 0 });
            expect("test ch, 0x80", { 0, 0, 0x8000, 0 }, 0, [](A& a)
            {
                a.test(x86::ch, 0x80);
            }, { { 0, 0, 0x8000, 0 }, 0x80, AllFlags, 0 });
            expect("not dx", { 0, 0, 0, 0x12340F0F }, 0, [](A& a)
            {
                a.not_(x86::dx);
            }, { { 0, 0, 0, 0x1234F0F0 }, 0, 0, 0 });
            expect("stc; inc eax", { 0x7FFFFFFF, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.inc(x86::eax);
            }, { { 0x80000000, 0, 0, 0 }, 0x885, AllFlags, 0 });
            expect("clc; dec al", { 0x100, 0, 0, 0 }, 0, [](A& a)
            {
                a.clc();
                a.dec(x86::al);
            }, { { 0x1FF, 0, 0, 0 }, 0x84, AllFlags, 0 });
            expect("cmp; inc ecx", { 1, 0, 0xFFFFFFFF, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, 2);
                a.inc(x86::ecx);
            }, { { 1, 0, 0, 0 }, 0x45, AllFlags, 0 });
            expect("cmc", { 0, 0, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::eax, 1);
                a.cmc();
            }, { { 0, 0, 0, 0 }, 0x84, AllFlags, 0 });
        });

        const TestCase s_Shifts("Shifts and rotates leave i386 results and flags", []
        {
            expect("shl eax, 1", { 0x80000001, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::eax, 1);
            }, { { 2, 0, 0, 0 }, 0x801, AllFlags, 0 });
            expect("shl al, 4", { 0x1F, 0, 0, 0 }, 0, [](A& a)
            {
                a.shl(x86::al, 4);
            }, { { 0xF0, 0, 0, 0 }, 0x85, ShiftFlags, 0 });
            expect("shr eax, cl", { 0x80000003, 0, 33, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, x86::cl);
            }, { { 0x40000001, 0, 0x21, 0 }, 0x801, AllFlags, 0 });
            // Shifts by CL of a value shifted by CL before CL changed, as BLACK's bit reader
            // does: each shift's count goes to CL after the value it shifts is computed. The
            // last shift's flags read, then none.
            expect("shr; mov cl; sub cl, ch; shl; shr", { 0x12345678, 0, 0x0305, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, x86::cl);
                a.mov(x86::cl, 0x20);
                a.sub(x86::cl, x86::ch);
                a.shl(x86::eax, x86::cl);
                a.shr(x86::eax, x86::cl);
            }, { { 3, 0, 0x031D, 0 }, 0x04, ShiftFlags, 0 });
            expect("shr; mov cl; sub cl, ch; shl; shr; and", { 0x12345678, 0, 0x0305, 0 }, 0, [](A& a)
            {
                a.shr(x86::eax, x86::cl);
                a.mov(x86::cl, 0x20);
                a.sub(x86::cl, x86::ch);
                a.shl(x86::eax, x86::cl);
                a.shr(x86::eax, x86::cl);
                a.and_(x86::ecx, 0xFFFF);
            }, { { 3, 0, 0x031D, 0 }, 0x04, AllFlags, 0 });
            expect("sar ax, 3", { 0x8008, 0, 0, 0 }, 0, [](A& a)
            {
                a.sar(x86::ax, 3);
            }, { { 0xF001, 0, 0, 0 }, 0x80, ShiftFlags, 0 });
            expect("sar eax, 31", { 0x80000000, 0, 0, 0 }, 0, [](A& a)
            {
                a.sar(x86::eax, 31);
            }, { { 0xFFFFFFFF, 0, 0, 0 }, 0x84, ShiftFlags, 0 });
            expect("stc; shl edx, cl by 0", { 0, 0, 0x20, 0x1234 }, 0, [](A& a)
            {
                a.stc();
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x20, 0x1234 }, 1, AllFlags, 0 });
            // The flags kept for a zero count are an ADD's on ESP, which no host ADD may
            // compute where its sum only goes into addresses.
            expect("cmp; sub esp, 4; add esp, 4; shl edx, cl by 0", { 0, 0, 0x20, 0x1234 }, 0, [](A& a)
            {
                a.cmp(x86::eax, 1);
                a.sub(x86::esp, 4);
                a.add(x86::esp, 4);
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x20, 0x1234 }, 0, Carry | Zero | 0x880, 0 });
            expect("xor; sub esp, 4; add esp, 4; shl edx, cl by 0", { 0, 0, 0x20, 0x1234 }, 0, [](A& a)
            {
                a.xor_(x86::eax, x86::eax);
                a.sub(x86::esp, 4);
                a.add(x86::esp, 4);
                a.shl(x86::edx, x86::cl);
            }, { { 0, 0, 0x20, 0x1234 }, 0, Carry | Zero | 0x880, 0 });
            expect("shl ecx, cl", { 0, 0, 3, 0 }, 0, [](A& a)
            {
                a.shl(x86::ecx, x86::cl);
            }, { { 0, 0, 0x18, 0 }, 0x04, ShiftFlags, 0 });
            expect("stc; ror eax, cl by 0", { 0x12345678, 0, 0x20, 0 }, 0, [](A& a)
            {
                a.stc();
                a.ror(x86::eax, x86::cl);
            }, { { 0x12345678, 0, 0x20, 0 }, 1, Carry, 0 });
            expect("shr dh, 1", { 0, 0, 0, 0x8100 }, 0, [](A& a)
            {
                a.shr(x86::dh, 1);
            }, { { 0, 0, 0, 0x4000 }, 0x801, AllFlags, 0 });
            expect("rol al, 1", { 0x81, 0, 0, 0 }, 0, [](A& a)
            {
                a.rol(x86::al, 1);
            }, { { 3, 0, 0, 0 }, 0x801, CarryOverflow, 0 });
            expect("ror eax, 8", { 0x12345678, 0, 0, 0 }, 0, [](A& a)
            {
                a.ror(x86::eax, 8);
            }, { { 0x78123456, 0, 0, 0 }, 0, Carry, 0 });
            expect("rol ax, cl", { 0x8001, 0, 20, 0 }, 0, [](A& a)
            {
                a.rol(x86::ax, x86::cl);
            }, { { 0x18, 0, 0x14, 0 }, 0, Carry, 0 });
            expect("ror cl, 1", { 0, 0, 0x01, 0 }, 0, [](A& a)
            {
                a.ror(x86::cl, 1);
            }, { { 0, 0, 0x80, 0 }, 0x801, CarryOverflow, 0 });
            expect("stc; rcl al, 1", { 0x81, 0, 0, 0 }, 0, [](A& a)
            {
                a.stc();
                a.rcl(x86::al, 1);
            }, { { 3, 0, 0, 0 }, 0x801, CarryOverflow, 0 });
            expect("clc; rcr eax, 1", { 3, 0, 0, 0 }, 0, [](A& a)
            {
                a.clc();
                a.rcr(x86::eax, 1);
            }, { { 1, 0, 0, 0 }, 1, CarryOverflow, 0 });
            expect("stc; rcl ax, cl by 18", { 0x8001, 0, 18, 0 }, 0, [](A& a)
            {
                a.stc();
                a.rcl(x86::ax, x86::cl);
            }, { { 3, 0, 18, 0 }, 1, Carry, 0 });
            expect("stc; rcr dl, 3", { 0, 0, 0, 0x10 }, 0, [](A& a)
            {
                a.stc();
                a.rcr(x86::dl, 3);
            }, { { 0, 0, 0, 0x22 }, 0, Carry, 0 });
            expect("shld eax, edx, 4", { 0x12345678, 0, 0, 0x9ABCDEF0 }, 0, [](A& a)
            {
                a.shld(x86::eax, x86::edx, 4);
            }, { { 0x23456789, 0, 0, 0x9ABCDEF0 }, 1, ShiftFlags, 0 });
            expect("shrd eax, edx, cl", { 0x12345678, 0, 1, 0x9ABCDEF1 }, 0, [](A& a)
            {
                a.shrd(x86::eax, x86::edx, x86::cl);
            }, { { 0x891A2B3C, 0, 1, 0x9ABCDEF1 }, 0x884, AllFlags, 0 });
            expect("shl [mem], 2", { 0, Buffer, 0, 0 }, 0xC0000001, [](A& a)
            {
                a.shl(x86::dword_ptr(x86::ebx), 2);
            }, { { 0, Buffer, 0, 0 }, 1, ShiftFlags, 4 });
        });

        const TestCase s_MultiplyDivide("MUL, IMUL, DIV and IDIV leave i386 results, flags and faults", []
        {
            expect("imul eax, ecx, 3", { 0, 0, 0x40000000, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ecx, 3);
            }, { { 0xC0000000, 0, 0x40000000, 0 }, 0x801, CarryOverflow, 0 });
            expect("imul eax, ecx", { 0xFFFFFFFE, 0, 3, 0 }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::ecx);
            }, { { 0xFFFFFFFA, 0, 3, 0 }, 0, CarryOverflow, 0 });
            expect("imul ecx", { 0x10000, 0, 0xFFFF0000, 0 }, 0, [](A& a)
            {
                a.imul(x86::ecx);
            }, { { 0, 0, 0xFFFF0000, 0xFFFFFFFF }, 0x801, CarryOverflow, 0 });
            expect("mul ecx", { 0xFFFFFFFF, 0, 0xFFFFFFFF, 0x55 }, 0, [](A& a)
            {
                a.mul(x86::ecx);
            }, { { 1, 0, 0xFFFFFFFF, 0xFFFFFFFE }, 0x801, CarryOverflow, 0 });
            expect("mul cl", { 0x12340080, 0, 2, 0 }, 0, [](A& a)
            {
                a.mul(x86::cl);
            }, { { 0x12340100, 0, 2, 0 }, 0x801, CarryOverflow, 0 });
            expect("imul cl", { 0x123400FF, 0, 0x80, 0 }, 0, [](A& a)
            {
                a.imul(x86::cl);
            }, { { 0x12340080, 0, 0x80, 0 }, 0x801, CarryOverflow, 0 });
            expect("imul cx", { 0x7FFF, 0, 2, 0xAAAA0000 }, 0, [](A& a)
            {
                a.imul(x86::cx);
            }, { { 0xFFFE, 0, 2, 0xAAAA0000 }, 0x801, CarryOverflow, 0 });
            expect("div ecx", { 0x00000005, 0, 7, 0x00000001 }, 0, [](A& a)
            {
                a.div(x86::ecx);
            }, { { 0x24924925, 0, 7, 2 }, 0, 0, 0 });
            expect("idiv ecx", { 0xFFFFFFF9, 0, 2, 0xFFFFFFFF }, 0, [](A& a)
            {
                a.idiv(x86::ecx);
            }, { { 0xFFFFFFFD, 0, 2, 0xFFFFFFFF }, 0, 0, 0 });
            expect("idiv cl", { 0x1234FF85, 0, 0x07, 0 }, 0, [](A& a)
            {
                a.idiv(x86::cl);
            }, { { 0x1234FCEF, 0, 7, 0 }, 0, 0, 0 });
            expect("div cx", { 0x00000003, 0, 0x10, 0x00000002 }, 0, [](A& a)
            {
                a.div(x86::cx);
            }, { { 0x2000, 0, 0x10, 3 }, 0, 0, 0 });
            expect("div dword [mem]", { 100, Buffer, 0, 0 }, 7, [](A& a)
            {
                a.div(x86::dword_ptr(x86::ebx));
            }, { { 0xE, Buffer, 0, 2 }, 0, 0, 7 });
            expectFault("div ecx by zero", { 1, 0, 0, 0 }, [](A& a)
            {
                a.div(x86::ecx);
            });
            expectFault("div ecx overflowing", { 0, 0, 1, 1 }, [](A& a)
            {
                a.div(x86::ecx);
            });
            expectFault("idiv ecx overflowing", { 0x80000000, 0, 0xFFFFFFFF, 0xFFFFFFFF }, [](A& a)
            {
                a.idiv(x86::ecx);
            });
            // The least i64 by -1, whose quotient is no i64 either.
            expectFault("idiv ecx of the least i64", { 0, 0, 0xFFFFFFFF, 0x80000000 }, [](A& a)
            {
                a.idiv(x86::ecx);
            });
            expect("idiv cx", { 0x1234FFF9, 0, 2, 0x5678FFFF }, 0, [](A& a)
            {
                a.idiv(x86::cx);
            }, { { 0x1234FFFD, 0, 2, 0x5678FFFF }, 0, 0, 0 });
            expectFault("div cx by zero", { 1, 0, 0x12340000, 0 }, [](A& a)
            {
                a.div(x86::cx);
            });
            // The compilers' signed division by a constant: CDQ, then IDIV of a register
            // the constant was moved to.
            expect("cdq, idiv by a constant", { 0xFFFFFFF0, 0, 0, 0x12345678 }, 0, [](A& a)
            {
                a.mov(x86::ecx, -4);
                a.cdq();
                a.idiv(x86::ecx);
            }, { { 4, 0, 0xFFFFFFFC, 0 }, 0, 0, 0 });
            // A dividend loaded in a block after the one that stored it, which cannot
            // divide it ahead: the host's division of the halves, and its fault the guest's.
            expect("div ecx of a loaded dividend", { 0, Buffer, 7, 1 }, 5, [](A& a)
            {
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.div(x86::ecx);
            }, { { 0x24924925, Buffer, 7, 2 }, 0, 0, 5 });
            expect("cdq, idiv ecx of a loaded dividend", { 0, Buffer, 2, 0 }, 0xFFFFFFF9, [](A& a)
            {
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.cdq();
                a.idiv(x86::ecx);
            }, { { 0xFFFFFFFD, Buffer, 2, 0xFFFFFFFF }, 0, 0, 0xFFFFFFF9 });
            expect("cdq, idiv of a loaded dividend by a constant", { 0, Buffer, 0, 0 }, 0xFFFFFFF0, [](A& a)
            {
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.mov(x86::ecx, -4);
                a.cdq();
                a.idiv(x86::ecx);
            }, { { 4, Buffer, 0xFFFFFFFC, 0 }, 0, 0, 0xFFFFFFF0 });
            expect("cwd, idiv cx of a loaded dividend", { 0, Buffer, 2, 0x56780000 }, 0x1234FFF9, [](A& a)
            {
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.cwd();
                a.idiv(x86::cx);
            }, { { 0x1234FFFD, Buffer, 2, 0x5678FFFF }, 0, 0, 0x1234FFF9 });
            expectFault("div ecx of a loaded dividend, overflowing", { 0, Buffer, 1, 1 }, [](A& a)
            {
                a.div(x86::ecx);
            }, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer), 5);
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
            });
            expectFault("idiv ecx of a loaded dividend, by zero", { 0, Buffer, 0, 0 }, [](A& a)
            {
                a.idiv(x86::ecx);
            }, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer), 0xFFFFFFF9);
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.cdq();
            });
            // The least i32 by -1 of a loaded dividend: the quotient alone overflows.
            expectFault("cdq, idiv ecx of a loaded least i32 by -1", { 0, Buffer, 0xFFFFFFFF, 0 }, [](A& a)
            {
                a.idiv(x86::ecx);
            }, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer), 0x80000000);
                newBlock(a);
                a.mov(x86::eax, x86::dword_ptr(x86::ebx));
                a.cdq();
            });
            // A divisor in the registers the division writes.
            expect("div eax", { 7, 0, 0, 0 }, 0, [](A& a)
            {
                a.div(x86::eax);
            }, { { 1, 0, 0, 0 }, 0, 0, 0 });
            expect("idiv eax", { 0xFFFFFFF9, 0, 0, 0xFFFFFFFF }, 0, [](A& a)
            {
                a.idiv(x86::eax);
            }, { { 1, 0, 0, 0 }, 0, 0, 0 });
            // With the flags written after them, the host's own division.
            expect("div ecx, then cmp", { 0x00000005, 0, 7, 0x00000001 }, 0, [](A& a)
            {
                a.div(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            }, { { 0x24924925, 0, 7, 2 }, 0x44, AllFlags, 0 });
            expect("idiv ecx, then cmp", { 0xFFFFFFF9, 0, 2, 0xFFFFFFFF }, 0, [](A& a)
            {
                a.idiv(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            }, { { 0xFFFFFFFD, 0, 2, 0xFFFFFFFF }, 0x44, AllFlags, 0 });
            expectFault("div ecx by zero, then cmp", { 1, 0, 0, 0 }, [](A& a)
            {
                a.div(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            });
            expectFault("idiv ecx overflowing, then cmp", { 0x80000000, 0, 0xFFFFFFFF, 0xFFFFFFFF }, [](A& a)
            {
                a.idiv(x86::ecx);
                a.cmp(x86::eax, x86::eax);
            });
        });

        const TestCase s_Bits("BT, BTS, BTR, BTC, BSF, BSR and BSWAP leave i386 results and flags", []
        {
            expect("bt eax, 5", { 0x20, 0, 0, 0 }, 0, [](A& a)
            {
                a.bt(x86::eax, 5);
            }, { { 0x20, 0, 0, 0 }, 1, Carry, 0 });
            expect("bts ecx, edx", { 0, 0, 0, 35 }, 0, [](A& a)
            {
                a.bts(x86::ecx, x86::edx);
            }, { { 0, 0, 8, 0x23 }, 0, Carry, 0 });
            expect("btr cx, 15", { 0, 0, 0xFFFF8001, 0 }, 0, [](A& a)
            {
                a.btr(x86::cx, 15);
            }, { { 0, 0, 0xFFFF0001, 0 }, 1, Carry, 0 });
            expect("btc [mem], edx", { 0, Buffer, 0, 33 }, 0x1, [](A& a)
            {
                a.btc(x86::dword_ptr(x86::ebx, -4), x86::edx);
            }, { { 0, Buffer, 0, 0x21 }, 0, Carry, 3 });
            expect("bt [mem], -1", { 0, Buffer + 4, 0, 0xFFFFFFFF }, 0x80000000, [](A& a)
            {
                a.bt(x86::dword_ptr(x86::ebx), x86::edx);
            }, { { 0, Buffer + 4, 0, 0xFFFFFFFF }, 1, Carry, 0x80000000 });
            expect("bsf eax, ecx", { 0x1234, 0, 0x00F00000, 0 }, 0, [](A& a)
            {
                a.bsf(x86::eax, x86::ecx);
            }, { { 0x14, 0, 0xF00000, 0 }, 0, Zero, 0 });
            expect("bsr eax, ecx", { 0x1234, 0, 0x00F00000, 0 }, 0, [](A& a)
            {
                a.bsr(x86::eax, x86::ecx);
            }, { { 0x17, 0, 0xF00000, 0 }, 0, Zero, 0 });
            expect("bsf eax, zero", { 0x1234, 0, 0, 0 }, 0, [](A& a)
            {
                a.bsf(x86::eax, x86::ecx);
            }, { { 0x1234, 0, 0, 0 }, 0x40, Zero, 0 });
            expect("bsr dx, cx", { 0, 0, 0x8000, 0xFFFF0000 }, 0, [](A& a)
            {
                a.bsr(x86::dx, x86::cx);
            }, { { 0, 0, 0x8000, 0xFFFF000F }, 0, Zero, 0 });
            expect("bswap edx", { 0, 0, 0, 0x11223344 }, 0, [](A& a)
            {
                a.bswap(x86::edx);
            }, { { 0, 0, 0, 0x44332211 }, 0, 0, 0 });
        });

        const TestCase s_Conditions("Conditions read the flags as the i386 does", []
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
            expect("setcc 1 < 2", { 1, 0, 2, 0 }, 0, all, { { 1, 0x1010001, 2, 0x1000001 }, 0x85, AllFlags, 0 });
            expect("setcc -1 < 1", { 0xFFFFFFFF, 0, 1, 0 }, 0, all, { { 0xFFFFFFFF, 1, 1, 0x1010000 }, 0x80, AllFlags, 0 });
            expect("setcc 5 = 5", { 5, 0, 5, 0 }, 0, all, { { 5, 0x1000001, 5, 1 }, 0x44, AllFlags, 0 });
            expect("setcc min - 1", { 0x80000000, 0, 1, 0 }, 0, all, { { 0x80000000, 1, 1, 0x1010101 }, 0x804, AllFlags, 0 });
            expect("cmovbe and cmova", { 1, 0, 2, 0 }, 0, [](A& a)
            {
                a.mov(x86::ebx, 0x11);
                a.mov(x86::edx, 0x22);
                a.cmp(x86::eax, x86::ecx);
                a.cmovbe(x86::ebx, x86::ecx);
                a.cmova(x86::edx, x86::ecx);
            }, { { 1, 2, 2, 0x22 }, 0x85, AllFlags, 0 });
            expect("cmovnp from memory", { 3, Buffer, 0, 0 }, 0x44, [](A& a)
            {
                a.add(x86::eax, 0);
                a.cmovnp(x86::ecx, x86::dword_ptr(x86::ebx));
                a.cmovp(x86::edx, x86::dword_ptr(x86::ebx));
            }, { { 3, Buffer, 0, 0x44 }, 4, AllFlags, 0x44 });
            // Branches on a subtraction's carry, which ends the block.
            expect("jbe and ja", { 1, 0, 2, 0 }, 0, [](A& a)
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
                expect(carry ? "stc; sbb; sbb" : "clc; sbb; sbb", { 5, 7, 1, 0 }, 0, [carry](A& a)
                {
                    asmjit::Label next = a.new_label();
                    carry ? a.stc() : a.clc();
                    a.jmp(next);
                    a.bind(next);
                    a.sbb(x86::eax, x86::ebx);
                    a.sbb(x86::eax, x86::ecx);
                }, { { carry ? 0xFFFFFFFBu : 0xFFFFFFFCu, 7, 1, 0 }, carry ? 0x80u : 0x84u, AllFlags, 0 });
                expect(carry ? "stc; sbb eax, eax; sbb eax, -1" : "clc; sbb eax, eax; sbb eax, -1", { 5, 0, 0, 0 }, 0, [carry](A& a)
                {
                    asmjit::Label next = a.new_label();
                    carry ? a.stc() : a.clc();
                    a.jmp(next);
                    a.bind(next);
                    a.sbb(x86::eax, x86::eax);
                    a.sbb(x86::eax, -1);
                }, { { carry ? 0xFFFFFFFFu : 1u, 0, 0, 0 }, Carry, Carry | Zero, 0 });
            }
            // ADC on CMP's borrow, then SBB on ADC's carry: neither's flags are kept.
            expect("cmp; adc; sbb, borrow", { 0x10, 2, 1, 2 }, 0, [](A& a)
            {
                a.cmp(x86::ecx, x86::edx);
                a.adc(x86::eax, 0xBA);
                a.sbb(x86::ebx, x86::edx);
            }, { { 0xCB, 0, 1, 2 }, 0x44, AllFlags, 0 });
            expect("cmp; adc; sbb, carry", { 0xFFFFFF50, 2, 3, 2 }, 0, [](A& a)
            {
                a.cmp(x86::ecx, x86::edx);
                a.adc(x86::eax, 0xBA);
                a.sbb(x86::ebx, x86::edx);
            }, { { 0xA, 0xFFFFFFFF, 3, 2 }, 0x85, AllFlags, 0 });
            // SBB's operand a SETcc whose CMP is computed late: SBB's carry, ADC's, still in
            // CF after.
            expect("cmp; setbe; add; cmp; adc; sbb", { 0x100, 0x10, 5, 0 }, 0, [](A& a)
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
            expect("add [m], ecx; adc eax, edx", { 5, 0, 0x20, 1 }, 0xFFFFFFF0, [](A& a)
            {
                a.add(x86::dword_ptr(Buffer), x86::ecx);
                a.adc(x86::eax, x86::edx);
            }, { { 7, 0, 0x20, 1 }, 0, AllFlags, 0x10 });
            // DEC of a SUB's value, computed at the DEC: CF still ADD's, from before the SUB.
            expect("sub; add; dec", { 0xFFFFFFFE, 0, 10, 3 }, 0, [](A& a)
            {
                a.sub(x86::ecx, x86::edx);
                a.add(x86::eax, 4);
                a.dec(x86::ecx);
            }, { { 2, 0, 6, 3 }, 0x05, AllFlags, 0 });
            // TEST's OF is the constant zero, as its CF is: JLE on it is still LE.
            for (const std::uint32_t value : { 0u, 5u, 0x80000000u })
            {
                expect("test; jle", { value, 0, 0, 0 }, 0, [](A& a)
                {
                    asmjit::Label taken = a.new_label();
                    a.test(x86::eax, x86::eax);
                    a.jle(taken);
                    a.mov(x86::ebx, 1);
                    a.bind(taken);
                }, { { value, value == 5 ? 1u : 0u, 0, 0 }, 0, Carry | 0x800, 0 });
            }
            // SBB of a register from itself, of the carry the block is entered with, then
            // SBB of -1 on its borrow.
            expect("stc; sbb ecx, ecx; sbb ecx, -1", { 0, 0, 5, 0 }, 0, [](A& a)
            {
                asmjit::Label entered = a.new_label();
                a.stc();
                a.jmp(entered);
                a.bind(entered);
                a.sbb(x86::ecx, x86::ecx);
                a.sbb(x86::ecx, -1);
            }, { { 0, 0, 0xFFFFFFFF, 0 }, 0x85, AllFlags, 0 });
            // A borrow carried through SBBs of a constant, as BLACK rounds a float.
            expect("add ecx, i; sbb eax, 0; sbb edx, 0", { 0, 0, 0x80000001, 0 }, 0, [](A& a)
            {
                a.add(x86::ecx, 0x7FFFFFFF);
                a.sbb(x86::eax, 0);
                a.sbb(x86::edx, 0);
            }, { { 0xFFFFFFFF, 0, 0, 0xFFFFFFFF }, 0x95, AllFlags, 0 });
            // Shifts by a count computed in the block, of which only CL's low 5 bits count.
            expect("add ecx; shl, shr, sar by cl", { 1, 0x23, 0, 0xFF }, 0, [](A& a)
            {
                a.mov(x86::ecx, x86::ebx);
                a.add(x86::ecx, x86::edx);
                a.shl(x86::eax, x86::cl);
                a.shr(x86::edx, x86::cl);
                a.sar(x86::ebx, x86::cl);
            }, { { 4, 8, 0x122, 0x3F }, 0x01, 0xC5, 0 });
            // IMUL of a register by an immediate, into itself and into another, and one
            // that overflows.
            expect("imul r, r, i", { 5, 0, 7, 0x7FFFFFFF }, 0, [](A& a)
            {
                a.imul(x86::eax, x86::eax, 0x38);
                a.imul(x86::ebx, x86::ecx, -3);
                a.imul(x86::edx, x86::edx, 2);
            }, { { 0x118, 0xFFFFFFEB, 7, 0xFFFFFFFE }, 0x801, 0x801, 0 });
            // Scalar f32 arithmetic one after the other on XMM0's lowest lane, its other
            // lanes kept: 1 times 2, plus 2, plus 2 there, 1 in lane 1.
            expect("mulss, addss, addss on xmm0; its lanes", { 0, 0, 0x40000000, 0 }, 0x3F800000, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 4), x86::ecx);
                a.movss(x86::xmm0, x86::dword_ptr(Buffer));
                a.shufps(x86::xmm0, x86::xmm0, 0);
                a.movss(x86::xmm1, x86::dword_ptr(Buffer + 4));
                a.mulss(x86::xmm0, x86::xmm1);
                a.addss(x86::xmm0, x86::xmm1);
                a.addss(x86::xmm0, x86::xmm1);
                a.movss(x86::dword_ptr(Buffer), x86::xmm0);
                a.shufps(x86::xmm0, x86::xmm0, 0x55);
                a.movss(x86::dword_ptr(Buffer + 4), x86::xmm0);
                a.mov(x86::ebx, x86::dword_ptr(Buffer + 4));
            }, { { 0, 0x3F800000, 0x40000000, 0 }, 0, 0, 0x40C00000 });
            // TEST of AH and of CH with constants: 0xA5 and 0x85, signed and of odd parity,
            // then 0x10 and 0x20, zero.
            expect("test ah, i; setnz; sets; test ch, i", { 0x1234A500, 0, 0x1000, 0 }, 0, [](A& a)
            {
                a.test(x86::ah, 0x85);
                a.setnz(x86::bl);
                a.sets(x86::dl);
                a.test(x86::ch, 0x20);
            }, { { 0x1234A500, 1, 0x1000, 1 }, 0x44, 0x8C5, 0 });
            // TEST of DH just loaded: 0x04 of 0x0400, one bit, of odd parity.
            expect("mov edx, [m]; test dh, i; setnz", { 0, 0, 0, 0 }, 0x0400, [](A& a)
            {
                a.mov(x86::edx, x86::dword_ptr(Buffer));
                a.test(x86::dh, 0x04);
                a.setnz(x86::bl);
            }, { { 0, 1, 0, 0x0400 }, 0, 0x8C5, 0x0400 });
            // LAHF into AH, the rest of EAX kept, and TEST of it: ZF and PF of an equal
            // compare, 0x46; then SF, AF, PF and CF of 5 less 6, 0x97.
            expect("cmp; lahf; test ah, i; setnz", { 0x12340000, 5, 0, 0 }, 0, [](A& a)
            {
                a.cmp(x86::ebx, 5);
                a.lahf();
                a.test(x86::ah, 0x44);
                a.setnz(x86::cl);
            }, { { 0x12344600, 5, 1, 0 }, 0x04, 0x8C5, 0 });
            expect("sub; lahf; test ah, i; setnz", { 0x12340000, 5, 0, 0 }, 0, [](A& a)
            {
                a.sub(x86::ebx, 6);
                a.lahf();
                a.test(x86::ah, 0x01);
                a.setnz(x86::cl);
            }, { { 0x12349700, 0xFFFFFFFF, 1, 0 }, 0, 0x8C5, 0 });
            // A carry into ADCs of a byte and of a register.
            expect("add cl, al; adc al, i; adc edx, ebx", { 0x12345680, 0x10, 0x0000FF90, 0x20 }, 0, [](A& a)
            {
                a.add(x86::cl, x86::al);
                a.adc(x86::al, 0x7F);
                a.adc(x86::edx, x86::ebx);
            }, { { 0x12345600, 0x10, 0x0000FF10, 0x31 }, 0x00, AllFlags, 0 });
            // SETcc into a register's low byte, its other bits kept.
            expect("test; setnz dl; setz cl", { 5, 0, 0xAABBCCFF, 0x12345600 }, 0, [](A& a)
            {
                a.test(x86::eax, x86::eax);
                a.setnz(x86::dl);
                a.setz(x86::cl);
            }, { { 5, 0, 0xAABBCC00, 0x12345601 }, 0x04, AllFlags, 0 });
            expect("lahf and sahf", { 0xC500, 0, 0, 0 }, 0, [](A& a)
            {
                a.sahf();
                a.mov(x86::eax, 0);
                a.lahf();
            }, { { 0xC700, 0, 0, 0 }, 0xC5, AllFlags, 0 });
        });

        const TestCase s_Extensions("Sign and zero extensions follow i386 semantics", []
        {
            expect("cbw, cwde, cdq", { 0x12345680, 0, 0, 0 }, 0, [](A& a)
            {
                a.cbw();
                a.mov(x86::ecx, x86::eax);
                a.cwde();
                a.cdq();
            }, { { 0xFFFFFF80, 0, 0x1234FF80, 0xFFFFFFFF }, 0, 0, 0 });
            expect("cwd", { 0x8000, 0, 0, 0x12345678 }, 0, [](A& a)
            {
                a.cwd();
            }, { { 0x8000, 0, 0, 0x1234FFFF }, 0, 0, 0 });
            expect("movsx and movzx", { 0, Buffer, 0, 0 }, 0x8081, [](A& a)
            {
                a.movsx(x86::eax, x86::byte_ptr(x86::ebx));
                a.movzx(x86::ecx, x86::word_ptr(x86::ebx));
                a.movsx(x86::dx, x86::al);
            }, { { 0xFFFFFF81, Buffer, 0x8081, 0xFF81 }, 0, 0, 0x8081 });
        });

        const TestCase s_Atomics("XCHG, XADD and CMPXCHG, locked or not, follow i386 semantics", []
        {
            expect("xadd eax, ecx", { 5, 0, 7, 0 }, 0, [](A& a)
            {
                a.xadd(x86::eax, x86::ecx);
            }, { { 0xC, 0, 5, 0 }, 4, AllFlags, 0 });
            expect("lock xadd [mem], ecx", { 0, Buffer, 0xFFFFFFFF, 0 }, 1, [](A& a)
            {
                a.lock().xadd(x86::dword_ptr(x86::ebx), x86::ecx);
            }, { { 0, Buffer, 1, 0 }, 0x45, AllFlags, 0 });
            expect("cmpxchg ecx, edx, equal", { 3, 0, 3, 9 }, 0, [](A& a)
            {
                a.cmpxchg(x86::ecx, x86::edx);
            }, { { 3, 0, 9, 9 }, 0x44, AllFlags, 0 });
            expect("cmpxchg ecx, edx, different", { 4, 0, 3, 9 }, 0, [](A& a)
            {
                a.cmpxchg(x86::ecx, x86::edx);
            }, { { 3, 0, 3, 9 }, 0, AllFlags, 0 });
            expect("lock cmpxchg [mem], equal", { 0x10, Buffer, 0, 0x20 }, 0x10, [](A& a)
            {
                a.lock().cmpxchg(x86::dword_ptr(x86::ebx), x86::edx);
            }, { { 0x10, Buffer, 0, 0x20 }, 0x44, AllFlags, 0x20 });
            expect("lock cmpxchg byte [mem], different", { 0x11, Buffer, 0, 0x20 }, 0x10, [](A& a)
            {
                a.lock().cmpxchg(x86::byte_ptr(x86::ebx), x86::dl);
            }, { { 0x10, Buffer, 0, 0x20 }, 0, AllFlags, 0x10 });
            expect("xchg [mem], ecx", { 0, Buffer, 0xAB, 0 }, 0xCD, [](A& a)
            {
                a.xchg(x86::dword_ptr(x86::ebx), x86::ecx);
            }, { { 0, Buffer, 0xCD, 0 }, 0, 0, 0xAB });
            expect("lock add word [mem]", { 0, Buffer, 0x8000, 0 }, 0x12348000, [](A& a)
            {
                a.lock().add(x86::word_ptr(x86::ebx), x86::cx);
            }, { { 0, Buffer, 0x8000, 0 }, 0x845, AllFlags, 0x12340000 });
            expect("lock dec [mem]", { 0, Buffer, 0, 0 }, 1, [](A& a)
            {
                a.stc();
                a.lock().dec(x86::dword_ptr(x86::ebx));
            }, { { 0, Buffer, 0, 0 }, 0x45, AllFlags, 0 });
            expect("lock bts [mem], 31", { 0, Buffer, 0, 0 }, 0x80000000, [](A& a)
            {
                a.lock().bts(x86::dword_ptr(x86::ebx), 31);
            }, { { 0, Buffer, 0, 0 }, 1, Carry, 0x80000000 });
        });

        const TestCase s_Strings("String instructions compare, scan and copy as the i386 does, in either direction", []
        {
            expect("repe cmpsb", { 0, 0, 4, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer + 0x10);
                a.mov(x86::dword_ptr(Buffer + 0x10), 0x44FF2211);
                a.rep().cmpsb();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer + 3, 1, Buffer + 0x13 }, 1, AllFlags, 0x44332211 });
            expect("repne scasw", { 0x3344, 0, 8, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::dword_ptr(Buffer + 4), 0x88776655);
                a.mov(x86::edi, Buffer);
                a.repne().scasw();
                a.mov(x86::edx, x86::edi);
            }, { { 0x3344, 0, 0, Buffer + 0x10 }, 4, AllFlags, 0x44332211 });
            expect("std; rep movsb", { 0, 0, 3, 0 }, 0x00332211, [](A& a)
            {
                a.std();
                a.mov(x86::esi, Buffer + 2);
                a.mov(x86::edi, Buffer + 3);
                a.rep().movsb();
                a.cld();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer - 1, 0, Buffer }, 0, 0, 0x33221111 });
            // Over itself, each element reads those written before it.
            expect("rep movsb over itself", { 0, 0, 3, 0 }, 0x44332211, [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer + 1);
                a.rep().movsb();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer + 3, 0, Buffer + 4 }, 0, 0, 0x11111111 });
            expect("std; rep movsw over itself", { 0, 0, 2, 0 }, 0x44332211, [](A& a)
            {
                a.std();
                a.mov(x86::esi, Buffer + 2);
                a.mov(x86::edi, Buffer + 1);
                a.rep().movsw();
                a.cld();
                a.mov(x86::ebx, x86::esi);
                a.mov(x86::edx, x86::edi);
            }, { { 0, Buffer - 2, 0, Buffer - 3 }, 0, 0, 0x44443333 });
            expect("std; rep stosw", { 0x5566, 0, 2, 0 }, 0x44332211, [](A& a)
            {
                a.std();
                a.mov(x86::edi, Buffer + 2);
                a.rep().stosw();
                a.cld();
                a.mov(x86::edx, x86::edi);
            }, { { 0x5566, 0, 0, Buffer - 2 }, 0, 0, 0x55665566 });
            expect("lodsd and stosw", { 0, 0, 0, 0 }, 0x11223344, [](A& a)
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
