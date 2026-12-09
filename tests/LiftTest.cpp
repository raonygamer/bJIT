#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include "bil/Interpreter.hpp"
#include "bil/Printer.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"
#include "magnum/BlockPass.hpp"
#include "translate/DecodedInstruction.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Memory.hpp>
#include <bjit/Recompiler.hpp>

#include <asmjit/x86.h>

#include <array>
#include <cstdint>
#include <format>
#include <functional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The i386 lifter, against the host: each case runs natively, as the translation runs it
// on x86-64, and lifted and interpreted, from the same registers, flags and memory; what
// they leave in the general registers, the flags the case defines and the memory around
// its buffer must match.
namespace bjit::tests
{
    namespace
    {
        namespace x86 = asmjit::x86;
        using A = x86::Assembler;

        constexpr Address Buffer = SyntheticXBE::DataAddress + 0x100;
        // Where the case's flags are stored as it ends.
        constexpr Address FlagsAt = Buffer + 0x80;
        // The memory the cases may change, which is set before each run and compared after.
        constexpr Address Region = Buffer - 0x40;
        constexpr std::uint32_t RegionSize = 0x100;
        // The interpreted run's stack, at the end of .data.
        constexpr Address StackTop = SyntheticXBE::DataAddress + 0x1F00;
        constexpr std::uint32_t ArithmeticFlagMask = 0x8D5;

        struct InputSet
        {
            // EAX, ECX, EDX, EBX, and, skipping ESP, EBP, ESI, EDI.
            std::array<std::uint32_t, 8> Registers;
            std::uint32_t Flags;
        };

        constexpr InputSet InputTable[] = {
            { { 0x7FFFFFFF, 0x00000001, 0x80000000, 0xFFFFFFFF, 0, 0x12345678, 0x00000000, 0x00000003 }, 0x202 },
            { { 0xDEADBEEF, 0x0000001F, 0x00000081, 0x7FFF8000, 0, 0xFFFF0001, 0x55AA55AA, 0x00000020 }, 0xAD7 },
            { { 0x00000000, 0x00000002, 0xFFFFFFFE, 0x00000080, 0, 0x00008000, 0x00000001, 0x00000010 }, 0x203 },
            { { 0x80000000, 0x00000007, 0x00000000, 0x0000FFFF, 0, 0x80000001, 0x7FFFFFFF, 0xFFFFFF80 }, 0xA96 },
        };

        void resetMemory()
        {
            for (std::uint32_t i = 0; i < RegionSize; i += 4)
            {
                store<std::uint32_t>(Region + i, 0x9E3779B9u * (i + 1) ^ (i << 20));
            }
        }

        std::vector<std::uint8_t> regionBytes()
        {
            std::vector<std::uint8_t> bytes(RegionSize);
            for (std::uint32_t i = 0; i < RegionSize; i++)
            {
                bytes[i] = load<std::uint8_t>(Region + i);
            }
            return bytes;
        }

        struct Outcome
        {
            std::array<std::uint32_t, 8> Registers{};
            std::vector<std::uint8_t> Memory;
            bool Finished = false;
            std::string Problem;
        };

        // Decodes the block at address as the translator does, up to the first instruction
        // that ends it.
        std::vector<DecodedInstruction> decodeBlock(const ZydisDecoder& decoder, Address address)
        {
            std::vector<DecodedInstruction> block;
            for (std::uint32_t count = 0; count < 64; count++)
            {
                DecodedInstruction& decoded = block.emplace_back();
                decoded.Address = address;
                if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, toPointer<const void>(address), ZYDIS_MAX_INSTRUCTION_LENGTH, &decoded.Instruction, decoded.Operands.data())))
                {
                    block.pop_back();
                    break;
                }
                address += decoded.Instruction.length;
                if (endsBlock(decoded.Instruction))
                {
                    break;
                }
            }
            return block;
        }

        // Runs the guest code at entry lifted, with Magnum's passes where optimized, and
        // interpreted, block after block, until it returns to ThreadExitAddress.
        Outcome interpret(const InputSet& inputs, bool optimized)
        {
            ZydisDecoder decoder;
            ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
            ThreadContext context{};
            context.GPR[4] = StackTop - 4;
            store<std::uint32_t>(StackTop - 4, ThreadExitAddress);
            context.EIP = SyntheticXBE::TextAddress;
            context.EFLAGS = inputs.Flags;
            bil::Interpreter interpreter;
            Outcome outcome;
            for (std::uint32_t blocks = 0; blocks < 100'000; blocks++)
            {
                if (context.EIP == ThreadExitAddress)
                {
                    outcome.Finished = true;
                    break;
                }
                const std::vector<DecodedInstruction> decoded = decodeBlock(decoder, context.EIP);
                bil::Block block{ .Layout = &lift::guestLayout() };
                lift::Lifter lifter(block);
                lifter.lift(decoded);
                if (optimized)
                {
                    magnum::optimize(block);
                }
                auto prepared = bil::Interpreter::prepare(block);
                if (!prepared)
                {
                    outcome.Problem = prepared.error().Message + "\n" + bil::print(block);
                    break;
                }
                const bil::BlockExit exit = interpreter.run(*prepared, &context);
                if (exit.Kind == bil::ExitKind::Stop)
                {
                    outcome.Problem = std::format("stopped, reason {} at 0x{:08X}\n{}", static_cast<unsigned>(exit.Reason), exit.Source, bil::print(block));
                    break;
                }
                context.EIP = exit.Target;
            }
            for (std::uint32_t i = 0; i < 8; i++)
            {
                outcome.Registers[i] = context.GPR[i];
            }
            outcome.Memory = regionBytes();
            return outcome;
        }

        // The flags the code leaves defined, as Zydis says each instruction defines them, from
        // all being defined at its start.
        std::uint32_t definedFlags(std::span<const std::uint8_t> code)
        {
            ZydisDecoder decoder;
            ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
            std::uint32_t defined = ArithmeticFlagMask;
            std::size_t offset = 0;
            ZydisDecodedInstruction instruction;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            while (offset < code.size() && ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, code.data() + offset, code.size() - offset, &instruction, operands)))
            {
                if (instruction.cpu_flags != nullptr)
                {
                    const std::uint32_t undefined = instruction.cpu_flags->undefined;
                    const std::uint32_t written = instruction.cpu_flags->modified | instruction.cpu_flags->set_0 | instruction.cpu_flags->set_1;
                    defined = ((defined & ~undefined) | (written & ~undefined)) & ArithmeticFlagMask;
                }
                offset += instruction.length;
            }
            return defined;
        }

        constexpr const char* RegisterNameTable[] = { "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI" };

        // Runs body natively and interpreted from each input set, and compares. ignored are
        // flags the case leaves undefined in ways Zydis does not tell.
        void expectSame(std::string_view name, const std::function<void(A&)>& body, std::uint32_t ignored = 0)
        {
            // The body alone, to find the flags it defines.
            asmjit::CodeHolder bodyHolder;
            bodyHolder.init(asmjit::Environment(asmjit::Arch::kX86), SyntheticXBE::TextAddress);
            A bodyAssembler(&bodyHolder);
            body(bodyAssembler);
            const asmjit::CodeBuffer& bodyBuffer = bodyHolder.text_section()->buffer();
            const std::uint32_t compared = definedFlags({ bodyBuffer.data(), bodyBuffer.size() }) & ~ignored;

            for (std::size_t set = 0; set < std::size(InputTable); set++)
            {
                const InputSet& inputs = InputTable[set];
                asmjit::CodeHolder holder;
                holder.init(asmjit::Environment(asmjit::Arch::kX86), SyntheticXBE::TextAddress);
                A a(&holder);
                a.push(inputs.Flags);
                a.popfd();
                const x86::Gp registers[] = { x86::eax, x86::ecx, x86::edx, x86::ebx, x86::esp, x86::ebp, x86::esi, x86::edi };
                for (std::uint32_t i = 0; i < 8; i++)
                {
                    if (i != 4)
                    {
                        a.mov(registers[i], inputs.Registers[i]);
                    }
                }
                body(a);
                a.pushfd();
                a.pop(x86::dword_ptr(FlagsAt));
                a.ret();
                // Label addresses taken as values are relocations until the code is placed.
                holder.relocate_to_base(SyntheticXBE::TextAddress);
                const asmjit::CodeBuffer& buffer = holder.text_section()->buffer();
                const std::vector<std::uint8_t> bytes(buffer.data(), buffer.data() + buffer.size());
                BJIT_CHECK(bytes.size() <= SyntheticXBE::TextSize);

                Recompiler recompiler;
                BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(bytes)).value()));
                resetMemory();
                const auto stop = tests::run(recompiler);
                BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
                if (!stop || stop->Reason != StopReason::ThreadExit)
                {
                    std::println(stderr, "{} [{}]: native run did not finish", name, set);
                    continue;
                }
                Outcome native;
                const RegisterState& out = stop->Registers;
                native.Registers = { out.EAX, out.ECX, out.EDX, out.EBX, out.ESP, out.EBP, out.ESI, out.EDI };
                native.Memory = regionBytes();

                for (const bool optimized : { false, true })
                {
                    resetMemory();
                    const Outcome lifted = interpret(inputs, optimized);
                    if (!lifted.Finished)
                    {
                        BJIT_CHECK(lifted.Finished);
                        std::println(stderr, "{} [{}{}]: {}", name, set, optimized ? ", optimized" : "", lifted.Problem);
                        continue;
                    }
                    bool same = true;
                    for (std::uint32_t i = 0; i < 8; i++)
                    {
                        if (i != 4 && native.Registers[i] != lifted.Registers[i])
                        {
                            std::println(stderr, "{} [{}{}]: {} native {:#010x} lifted {:#010x}", name, set, optimized ? ", optimized" : "", RegisterNameTable[i], native.Registers[i], lifted.Registers[i]);
                            same = false;
                        }
                    }
                    const std::uint32_t flagsOffset = FlagsAt - Region;
                    for (std::uint32_t i = 0; i < RegionSize; i++)
                    {
                        const bool flags = i >= flagsOffset && i < flagsOffset + 4;
                        if (!flags && native.Memory[i] != lifted.Memory[i])
                        {
                            std::println(stderr, "{} [{}{}]: memory {:#x} native {:#04x} lifted {:#04x}", name, set, optimized ? ", optimized" : "", Region + i, native.Memory[i], lifted.Memory[i]);
                            same = false;
                        }
                    }
                    const auto flagsOf = [&](const Outcome& outcome)
                    {
                        std::uint32_t value = 0;
                        for (std::uint32_t i = 0; i < 4; i++)
                        {
                            value |= std::uint32_t{ outcome.Memory[flagsOffset + i] } << (i * 8);
                        }
                        return value;
                    };
                    if ((flagsOf(native) & compared) != (flagsOf(lifted) & compared))
                    {
                        std::println(stderr, "{} [{}{}]: flags native {:#05x} lifted {:#05x}, compared {:#05x}", name, set, optimized ? ", optimized" : "", flagsOf(native) & compared, flagsOf(lifted) & compared, compared);
                        same = false;
                    }
                    BJIT_CHECK(same);
                }
            }
        }

        const auto dword = [](Address address)
        {
            return x86::dword_ptr(address);
        };

        const TestCase s_Arithmetic("Lifted ALU instructions match the host's", []
        {
            const std::pair<const char*, std::function<void(A&, const x86::Gp&, const x86::Gp&)>> OperationTable[] = {
                { "add", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.add(d, s);
            } },
                { "or", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.or_(d, s);
            } },
                { "adc", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.adc(d, s);
            } },
                { "sbb", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.sbb(d, s);
            } },
                { "and", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.and_(d, s);
            } },
                { "sub", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.sub(d, s);
            } },
                { "xor", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.xor_(d, s);
            } },
                { "cmp", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.cmp(d, s);
            } },
                { "test", [](A& a, const x86::Gp& d, const x86::Gp& s)
            {
                a.test(d, s);
            } },
            };
            for (const auto& [name, emit] : OperationTable)
            {
                expectSame(std::format("{} eax, ebx", name), [&](A& a)
                {
                    emit(a, x86::eax, x86::ebx);
                });
                expectSame(std::format("{} ah, cl", name), [&](A& a)
                {
                    emit(a, x86::ah, x86::cl);
                });
                expectSame(std::format("{} dx, si", name), [&](A& a)
                {
                    emit(a, x86::dx, x86::si);
                });
                expectSame(std::format("{} bl, dl", name), [&](A& a)
                {
                    emit(a, x86::bl, x86::dl);
                });
                expectSame(std::format("{} edx, edx", name), [&](A& a)
                {
                    emit(a, x86::edx, x86::edx);
                });
            }
            expectSame("movsx edx, bh; movzx eax, ch; mov si, dx", [](A& a)
            {
                a.movsx(x86::edx, x86::bh);
                a.movzx(x86::eax, x86::ch);
                a.mov(x86::si, x86::dx);
            });
            expectSame("mov eax, ebx; add eax, ecx; mov edx, eax; mov eax, 0; cmp esi, edi", [](A& a)
            {
                a.mov(x86::eax, x86::ebx);
                a.add(x86::eax, x86::ecx);
                a.mov(x86::edx, x86::eax);
                a.mov(x86::eax, 0);
                a.cmp(x86::esi, x86::edi);
            });
            // Flag groups the passes cut down to CF or OF, which a later instruction reads.
            expectSame("xor ebx, 0x55; dec ecx; adc eax, 0", [](A& a)
            {
                a.xor_(x86::ebx, 0x55);
                a.dec(x86::ecx);
                a.adc(x86::eax, 0);
            });
            expectSame("neg edx; inc eax; adc esi, 0", [](A& a)
            {
                a.neg(x86::edx);
                a.inc(x86::eax);
                a.adc(x86::esi, 0);
            });
            expectSame("imul edx, eax, 0x7DB90C71; inc esi; adc edi, 0", [](A& a)
            {
                a.imul(x86::edx, x86::eax, 0x7DB90C71);
                a.inc(x86::esi);
                a.adc(x86::edi, 0);
            });
            expectSame("shr edi, 5; lea edx, [edx + edx * 2 + 0x798C]; adc eax, 0", [](A& a)
            {
                a.shr(x86::edi, 5);
                a.lea(x86::edx, x86::ptr(x86::edx, x86::edx, 1, 0x798C));
                a.adc(x86::eax, 0);
            });
            expectSame("imul ebx, edx, 0x6D888A5D; ror edx, 12", [](A& a)
            {
                a.imul(x86::ebx, x86::edx, 0x6D888A5D);
                a.ror(x86::edx, 12);
            });
            // An address of three registers, whose flags-free LEAs keep the SUB's flags.
            expectSame("add ebx, edi; sub edi, eax; lea ebx, [ebx + edx + 0x5FB]", [](A& a)
            {
                a.add(x86::ebx, x86::edi);
                a.sub(x86::edi, x86::eax);
                a.lea(x86::ebx, x86::ptr(x86::ebx, x86::edx, 0, 0x5FB));
            });
            // A compare whose right operand is a flag made a register: no carry in.
            expectSame("sets dl; movzx edx, dl; cmp ebx, edx; cmovg eax, ecx", [](A& a)
            {
                a.sets(x86::dl);
                a.movzx(x86::edx, x86::dl);
                a.cmp(x86::ebx, x86::edx);
                a.cmovg(x86::eax, x86::ecx);
            });
            // Constants folded where no flag reads them, kept where one does.
            expectSame("mov ecx, 3; mov edx, ecx; add edx, 4; lea esi, [edx * 4 + 8]; shl ecx, 2; xor edi, edi; sub edi, ecx; cmp esi, edx", [](A& a)
            {
                a.mov(x86::ecx, 3);
                a.mov(x86::edx, x86::ecx);
                a.add(x86::edx, 4);
                a.lea(x86::esi, x86::ptr(0, x86::edx, 2, 8));
                a.shl(x86::ecx, 2);
                a.xor_(x86::edi, x86::edi);
                a.sub(x86::edi, x86::ecx);
                a.cmp(x86::esi, x86::edx);
            });
            expectSame("add eax, -1", [](A& a)
            {
                a.add(x86::eax, -1);
            });
            expectSame("sub ecx, 0x7F", [](A& a)
            {
                a.sub(x86::ecx, 0x7F);
            });
            expectSame("adc [buffer], edx", [](A& a)
            {
                a.adc(dword(Buffer), x86::edx);
            });
            // Loads of what the block stored or loaded, and those it must not forward.
            expectSame("mov [buffer], eax; add [buffer], ecx; mov ebx, [buffer]; mov edx, [buffer + 8]; mov esi, [buffer + 8]", [](A& a)
            {
                a.mov(dword(Buffer), x86::eax);
                a.add(dword(Buffer), x86::ecx);
                a.mov(x86::ebx, dword(Buffer));
                a.mov(x86::edx, dword(Buffer + 8));
                a.mov(x86::esi, dword(Buffer + 8));
            });
            expectSame("mov [buffer], eax; mov [buffer + 1], cl; mov edx, [buffer]; mov bx, [buffer + 2]", [](A& a)
            {
                a.mov(dword(Buffer), x86::eax);
                a.mov(x86::byte_ptr(Buffer + 1), x86::cl);
                a.mov(x86::edx, dword(Buffer));
                a.mov(x86::bx, x86::word_ptr(Buffer + 2));
            });
            expectSame("stores through two registers at one address", [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer + 4);
                a.mov(x86::dword_ptr(x86::esi, 4), x86::eax);
                a.mov(x86::dword_ptr(x86::edi), x86::ebx);
                a.mov(x86::ecx, x86::dword_ptr(x86::esi, 4));
            });
            expectSame("push eax; push ebx; pop ecx; pop edx; push 5; mov ebp, [esp]; pop esi", [](A& a)
            {
                a.push(x86::eax);
                a.push(x86::ebx);
                a.pop(x86::ecx);
                a.pop(x86::edx);
                a.push(5);
                a.mov(x86::ebp, x86::dword_ptr(x86::esp));
                a.pop(x86::esi);
            });
            expectSame("sbb ebx, [buffer + 4]", [](A& a)
            {
                a.sbb(x86::ebx, dword(Buffer + 4));
            });
            expectSame("cmp byte [buffer + 1], al", [](A& a)
            {
                a.cmp(x86::byte_ptr(Buffer + 1), x86::al);
            });
            expectSame("xor word [buffer + 2], 0x1234", [](A& a)
            {
                a.xor_(x86::word_ptr(Buffer + 2), 0x1234);
            });
            expectSame("inc, dec", [](A& a)
            {
                a.inc(x86::eax);
                a.dec(x86::bl);
                a.inc(dword(Buffer));
            });
            expectSame("neg eax", [](A& a)
            {
                a.neg(x86::eax);
            });
            expectSame("neg cl; not edx", [](A& a)
            {
                a.neg(x86::cl);
                a.not_(x86::edx);
            });
            expectSame("lock add, xadd, cmpxchg, xchg", [](A& a)
            {
                a.lock().add(dword(Buffer), x86::eax);
                a.lock().xadd(dword(Buffer + 4), x86::ebx);
                a.lock().cmpxchg(dword(Buffer + 8), x86::ecx);
                a.xchg(dword(Buffer + 12), x86::edx);
                a.lock().dec(dword(Buffer + 16));
                a.lock().and_(dword(Buffer + 20), x86::esi);
            });
            expectSame("lock bts, btr, btc", [](A& a)
            {
                a.lock().bts(dword(Buffer), 5);
                a.lock().btr(dword(Buffer + 4), 17);
                a.and_(x86::ecx, 31);
                a.lock().btc(dword(Buffer + 8), x86::ecx);
                a.lock().bts(x86::word_ptr(Buffer + 12), 3);
            });
            expectSame("cmpxchg matching", [](A& a)
            {
                a.mov(x86::eax, dword(Buffer));
                a.cmpxchg(dword(Buffer), x86::ecx);
                a.cmpxchg(x86::ebx, x86::edx);
                a.mov(x86::eax, x86::esi);
                a.cmpxchg(x86::esi, x86::edi);
            });
            expectSame("xadd, xchg registers", [](A& a)
            {
                a.xadd(x86::eax, x86::ecx);
                a.xchg(x86::ebx, x86::edx);
                a.xchg(x86::al, x86::ah);
            });
        });

        const TestCase s_Multiply("Lifted multiplication and division match the host's", []
        {
            expectSame("imul eax, ebx", [](A& a)
            {
                a.imul(x86::eax, x86::ebx);
            });
            expectSame("imul dx, cx, 300", [](A& a)
            {
                a.imul(x86::dx, x86::cx, 300);
            });
            expectSame("imul esi, [buffer], -7", [](A& a)
            {
                a.imul(x86::esi, dword(Buffer), -7);
            });
            // The passes make sext(sext(bh)) one extension, which IMUL's operand is not.
            expectSame("movsx edx, bh; imul edi, edx, 0xB6784BBF; movzx ecx, bl; shl ecx, 3", [](A& a)
            {
                a.movsx(x86::edx, x86::bh);
                a.imul(x86::edi, x86::edx, 0xB6784BBF);
                a.movzx(x86::ecx, x86::bl);
                a.shl(x86::ecx, 3);
            });
            expectSame("mul ebx", [](A& a)
            {
                a.mul(x86::ebx);
            });
            expectSame("imul ecx", [](A& a)
            {
                a.imul(x86::ecx);
            });
            expectSame("mul cl; imul byte [buffer]", [](A& a)
            {
                a.mul(x86::cl);
                a.mov(x86::ebx, x86::eax);
                a.imul(x86::byte_ptr(Buffer));
            });
            expectSame("mul si", [](A& a)
            {
                a.mul(x86::si);
            });
            expectSame("div", [](A& a)
            {
                a.mov(x86::edx, 3);
                a.mov(x86::ecx, 0x10001);
                a.div(x86::ecx);
                a.mov(x86::ebx, x86::eax);
                a.mov(x86::eax, 1000);
                a.mov(x86::cl, 7);
                a.div(x86::cl);
                a.mov(x86::esi, x86::eax);
                a.mov(x86::dx, 2);
                a.mov(x86::ax, 0x1234);
                a.mov(x86::cx, 0x100);
                a.div(x86::cx);
            });
            expectSame("idiv", [](A& a)
            {
                a.mov(x86::eax, -1000);
                a.cdq();
                a.mov(x86::ecx, 7);
                a.idiv(x86::ecx);
                a.mov(x86::ebx, x86::edx);
                a.mov(x86::ax, -100);
                a.mov(x86::cl, -9);
                a.idiv(x86::cl);
            });
        });

        const TestCase s_Shift("Lifted shifts and rotates match the host's", []
        {
            // OF is defined for counts of 1 only.
            constexpr std::uint32_t OF = 0x800;
            expectSame("shl eax, 1; shr ebx, 1; sar edx, 1", [](A& a)
            {
                a.shl(x86::eax, 1);
                a.shr(x86::ebx, 1);
                a.sar(x86::edx, 1);
            });
            expectSame("shl eax, 5", [](A& a)
            {
                a.shl(x86::eax, 5);
            }, OF);
            expectSame("shr ebx, 31", [](A& a)
            {
                a.shr(x86::ebx, 31);
            }, OF);
            expectSame("sar edx, cl", [](A& a)
            {
                a.sar(x86::edx, x86::cl);
            }, OF);
            expectSame("shl esi, cl", [](A& a)
            {
                a.shl(x86::esi, x86::cl);
            }, OF);
            expectSame("shr ax, 3; shl dl, 2", [](A& a)
            {
                a.shr(x86::ax, 3);
                a.shl(x86::dl, 2);
            }, OF);
            expectSame("sar byte [buffer + 3], 1", [](A& a)
            {
                a.sar(x86::byte_ptr(Buffer + 3), 1);
            });
            expectSame("rol eax, 1; ror ebx, 1", [](A& a)
            {
                a.rol(x86::eax, 1);
                a.ror(x86::ebx, 1);
            });
            expectSame("rol edx, cl", [](A& a)
            {
                a.rol(x86::edx, x86::cl);
            }, OF);
            expectSame("ror al, 3; rol si, 12", [](A& a)
            {
                a.ror(x86::al, 3);
                a.rol(x86::si, 12);
            }, OF);
            expectSame("rcl eax, 1; rcr ebx, 1", [](A& a)
            {
                a.rcl(x86::eax, 1);
                a.rcr(x86::ebx, 1);
            });
            expectSame("rcl edx, cl", [](A& a)
            {
                a.rcl(x86::edx, x86::cl);
            }, OF);
            expectSame("rcr al, 5; rcl si, 9", [](A& a)
            {
                a.rcr(x86::al, 5);
                a.rcl(x86::si, 9);
            }, OF);
            expectSame("shld eax, ebx, 8; shrd edx, esi, 1", [](A& a)
            {
                a.shld(x86::eax, x86::ebx, 8);
                a.shrd(x86::edx, x86::esi, 1);
            }, OF);
            expectSame("shrd [buffer], edi, cl", [](A& a)
            {
                a.shrd(dword(Buffer), x86::edi, x86::cl);
            }, OF);
        });

        const TestCase s_Bits("Lifted bit instructions match the host's", []
        {
            expectSame("bt, bts, btr, btc on registers", [](A& a)
            {
                a.bt(x86::eax, x86::ecx);
                a.bts(x86::ebx, 3);
                a.btr(x86::edx, x86::esi);
                a.btc(x86::di, 15);
            });
            expectSame("bts, btc in memory, by register", [](A& a)
            {
                a.and_(x86::ecx, 0xFF);
                a.and_(x86::edi, 0x3F);
                a.and_(x86::edx, 0x7F);
                a.bts(dword(Buffer), x86::ecx);
                a.lock().btc(dword(Buffer + 8), x86::edi);
                a.bt(dword(Buffer + 4), x86::edx);
            });
            expectSame("bsf, bsr", [](A& a)
            {
                a.bsf(x86::esi, x86::eax);
                a.bsr(x86::edi, x86::ebx);
                a.bsf(x86::dx, x86::cx);
            });
            expectSame("bswap, conversions", [](A& a)
            {
                a.bswap(x86::eax);
                a.cbw();
                a.cwde();
                a.mov(x86::ebx, x86::eax);
                a.mov(x86::eax, x86::edx);
                a.cwd();
                a.mov(x86::ecx, x86::edx);
                a.cdq();
            });
            expectSame("movzx, movsx, lea", [](A& a)
            {
                a.movzx(x86::eax, x86::bh);
                a.movsx(x86::ecx, x86::byte_ptr(Buffer + 3));
                a.movsx(x86::dx, x86::bl);
                a.movzx(x86::esi, x86::word_ptr(Buffer + 6));
                a.lea(x86::edi, x86::ptr(x86::ebx, x86::edi, 2, -12));
                a.lea(x86::bx, x86::ptr(x86::eax, 0x10000));
            });
            expectSame("lahf, sahf, clc, stc, cmc", [](A& a)
            {
                a.lahf();
                a.mov(x86::ebx, x86::eax);
                a.mov(x86::ah, 0xD5);
                a.sahf();
                a.cmc();
                a.setc(x86::cl);
                a.stc();
                a.setc(x86::ch);
                a.clc();
            });
            expectSame("xlat", [](A& a)
            {
                a.mov(x86::ebx, Buffer);
                a.and_(x86::eax, 0x3F);
                a.xlatb();
            });
        });

        const TestCase s_Conditions("Lifted conditions match the host's", []
        {
            for (std::uint32_t code = 0; code < 16; code++)
            {
                expectSame(std::format("setcc {} after cmp", code), [code](A& a)
                {
                    a.cmp(x86::eax, x86::ebx);
                    const auto cond = static_cast<x86::CondCode>(code);
                    a.emit(x86::Inst::setcc_from_cond(cond), x86::cl);
                    a.cmp(x86::dl, x86::bl);
                    a.emit(x86::Inst::setcc_from_cond(cond), x86::ch);
                    a.emit(x86::Inst::cmovcc_from_cond(cond), x86::esi, x86::edi);
                });
            }
        });

        const TestCase s_Stack("Lifted stack instructions match the host's", []
        {
            expectSame("push, pop", [](A& a)
            {
                a.push(x86::eax);
                a.push(dword(Buffer));
                a.push(-5);
                a.push(x86::esp);
                a.pop(x86::ebx);
                a.sub(x86::ebx, x86::esp);
                a.pop(dword(Buffer + 8));
                a.pop(x86::ecx);
                a.pop(x86::edx);
            });
            expectSame("pushad, popad", [](A& a)
            {
                a.pushad();
                a.mov(x86::eax, 1);
                a.mov(x86::esi, 2);
                a.mov(x86::ebx, x86::ptr(x86::esp, 12));
                a.sub(x86::ebx, x86::esp);
                a.mov(dword(Buffer), x86::ebx);
                a.popad();
            });
            expectSame("pushfd, popfd", [](A& a)
            {
                a.pushfd();
                a.pop(x86::eax);
                a.and_(x86::eax, 0x8D5);
                // Only the arithmetic flags and DF: TF would trap.
                a.and_(x86::ebx, 0xCD5);
                a.or_(x86::ebx, 0x202);
                a.push(x86::ebx);
                a.popfd();
                a.std();
                a.pushfd();
                a.pop(x86::ecx);
                a.cld();
            });
            expectSame("enter-like frame, leave", [](A& a)
            {
                a.push(x86::ebp);
                a.mov(x86::ebp, x86::esp);
                a.push(x86::eax);
                a.push(x86::ebx);
                a.mov(x86::ecx, x86::ptr(x86::ebp, -4));
                a.leave();
                a.mov(x86::edx, x86::ebp);
            });
        });

        const TestCase s_Strings("Lifted string instructions match the host's", []
        {
            expectSame("rep movsd, rep stosb", [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer + 0x40);
                a.mov(x86::ecx, 5);
                a.rep().movsd();
                a.mov(x86::ecx, 7);
                a.rep().stosb();
                a.mov(x86::ecx, 0);
                a.rep().movsb();
            });
            // Their steps folded from a DF set in the block.
            expectSame("cld; stosd; movsb; std; stosw; cld", [](A& a)
            {
                a.mov(x86::esi, Buffer + 0x10);
                a.mov(x86::edi, Buffer + 0x30);
                a.cld();
                a.stosd();
                a.movsb();
                a.std();
                a.stosw();
                a.cld();
            });
            expectSame("std; lodsw; stosd; cld", [](A& a)
            {
                a.mov(x86::esi, Buffer + 0x10);
                a.mov(x86::edi, Buffer + 0x30);
                a.std();
                a.lodsw();
                a.stosd();
                a.cld();
            });
            expectSame("repe cmpsb, repne scasb", [](A& a)
            {
                a.mov(x86::esi, Buffer);
                a.mov(x86::edi, Buffer);
                a.mov(x86::ecx, 6);
                a.repe().cmpsb();
                a.mov(x86::ebx, x86::ecx);
                a.mov(x86::edi, Buffer);
                a.mov(x86::al, x86::byte_ptr(Buffer + 9));
                a.mov(x86::ecx, 0x20);
                a.repne().scasb();
            });
        });

        // x87 cases leave their results in Out, from the registers stored at In and the
        // control word at Control, set before each to round to 53 bits, as an f64 does.
        constexpr Address Out = Buffer;
        constexpr Address In = Buffer + 0x40;
        constexpr Address Control = Buffer + 0x7C;
        // Outside the compared region: what FNSAVE writes holds the host's own pointers.
        constexpr Address SaveArea = SyntheticXBE::DataAddress + 0x800;

        void x87Prologue(A& a, std::uint16_t control = 0x027F)
        {
            const x86::Gp registers[] = { x86::eax, x86::ecx, x86::edx, x86::ebx, x86::esp, x86::ebp, x86::esi, x86::edi };
            for (std::uint32_t i = 0; i < 8; i++)
            {
                if (i != 4)
                {
                    a.mov(dword(In + i * 4), registers[i]);
                }
            }
            a.mov(x86::word_ptr(Control), control);
            a.fninit();
            a.fldcw(x86::word_ptr(Control));
        }

        // The status word's C0, C2, C3 and TOP, into AX; the exception bits, which are not
        // kept, cleared, and C1, which loads, stores and arithmetic set where they rounded
        // up, which is not kept either.
        void storeStatus(A& a)
        {
            a.fnstsw(x86::ax);
            a.and_(x86::eax, 0x7D00);
        }

        const auto input = [](std::uint32_t reg)
        {
            return dword(In + reg * 4);
        };

        const TestCase s_X87("Lifted x87 instructions match the host's", []
        {
            expectSame("fild, arithmetic, fstp", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fild(input(3));
                a.fadd(x86::st0, x86::st1);
                a.fmul(x86::st1, x86::st0);
                a.fsubrp(x86::st1);
                a.fild(input(1));
                a.fdivr(x86::st0, x86::st1);
                a.fstp(x86::qword_ptr(Out));
                a.fidiv(input(1));
                a.fisub(input(5));
                a.fimul(input(6));
                a.fst(x86::qword_ptr(Out + 8));
                a.fdiv(x86::qword_ptr(Out));
                a.fsubr(x86::dword_ptr(In + 7 * 4));
                a.fstp(x86::qword_ptr(Out + 16));
                storeStatus(a);
            });
            // BLACK's clock at 0xC460B: a product stored as a single, another value loaded
            // into the register it was in, then the single loaded back and compared.
            expectSame("fmul, fstp m32, fld, fld m32, fucomip", [](A& a)
            {
                x87Prologue(a, 0x007F);
                a.mov(dword(Out + 8), 0x3A83126F);
                a.mov(dword(Out + 12), 0x3F800000);
                a.fild(input(0));
                a.fmul(dword(Out + 8));
                a.fstp(dword(Out));
                a.fld(dword(Out + 12));
                a.fld(dword(Out));
                a.fucomip(x86::st1);
                a.fstp(x86::st0);
                a.setb(x86::al);
                a.setz(x86::ah);
                a.mov(dword(Out + 4), x86::eax);
            });
            // BLACK's fractional part at 0xC43C4: FIST rounds in the control word's mode,
            // here in single precision as BLACK sets it, and in each rounding mode.
            for (const std::uint16_t control : { 0x007F, 0x047F, 0x087F, 0x0C7F, 0x027F })
            {
                expectSame(std::format("fld, fist, fisub, fstp in {:#06x}", control), [control](A& a)
                {
                    x87Prologue(a, control);
                    // 2.5, a tie, and -2.7.
                    const std::uint32_t values[] = { 0x40200000, 0xC02CCCCD };
                    for (std::uint32_t i = 0; i < 2; i++)
                    {
                        a.mov(dword(Out + i * 12), values[i]);
                        a.fld(dword(Out + i * 12));
                        a.fist(dword(Out + i * 12 + 4));
                        a.fisub(dword(Out + i * 12 + 4));
                        a.fstp(dword(Out + i * 12 + 8));
                    }
                    storeStatus(a);
                });
            }
            expectSame("fld and fst of each width", [](A& a)
            {
                x87Prologue(a);
                a.mov(dword(Out), 0x3FC00000);
                a.mov(dword(Out + 4), 0x9999999A);
                a.mov(dword(Out + 8), 0xBFB99999);
                // 1.25 as an 80-bit float.
                a.mov(dword(Out + 16), 0);
                a.mov(dword(Out + 20), 0xA0000000);
                a.mov(x86::word_ptr(Out + 24), 0x3FFF);
                a.fld(x86::dword_ptr(Out));
                a.fld(x86::qword_ptr(Out + 4));
                a.fld(x86::tword_ptr(Out + 16));
                a.fild(input(2));
                a.fmul(x86::st0, x86::st3);
                a.fstp(x86::tword_ptr(Out + 32));
                a.fadd(x86::st0, x86::st1);
                a.fst(x86::dword_ptr(Out + 44));
                a.fld(x86::st2);
                a.fstp(x86::st3);
                a.fxch(x86::st2);
                a.fstp(x86::qword_ptr(Out + 48));
                a.fstp(x86::qword_ptr(Out + 56));
                storeStatus(a);
            });
            expectSame("constants, popping arithmetic", [](A& a)
            {
                x87Prologue(a);
                a.fld1();
                a.fldpi();
                a.fldl2e();
                a.fldlg2();
                a.fldln2();
                a.fldl2t();
                a.fldz();
                a.faddp(x86::st1);
                a.faddp(x86::st1);
                a.faddp(x86::st1);
                a.fmulp(x86::st1);
                a.fdivp(x86::st1);
                a.fsubp(x86::st1);
                a.fstp(x86::qword_ptr(Out + 8));
                storeStatus(a);
            });
            for (std::uint32_t mode = 0; mode < 4; mode++)
            {
                expectSame(std::format("fist, fistp, frndint, rounding {}", mode), [mode](A& a)
                {
                    x87Prologue(a, static_cast<std::uint16_t>(0x027F | (mode << 10)));
                    a.fild(input(0));
                    a.fidiv(input(7));
                    a.fist(dword(Out));
                    a.fild(input(3));
                    a.fidiv(input(1));
                    a.fist(x86::word_ptr(Out + 4));
                    a.fld(x86::st0);
                    a.frndint();
                    a.fistp(x86::qword_ptr(Out + 8));
                    a.fisttp(dword(Out + 16));
                    a.fistp(x86::word_ptr(Out + 20));
                    storeStatus(a);
                });
            }
            expectSame("fcom, fucomp, ftst, fxam into the status word", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fild(input(3));
                a.fcom(x86::st1);
                a.fnstsw(x86::ax);
                a.mov(x86::ebx, x86::eax);
                a.fcom(dword(In + 5 * 4));
                a.fnstsw(x86::ax);
                a.mov(x86::ecx, x86::eax);
                a.ficom(input(3));
                a.fnstsw(x86::ax);
                a.mov(x86::edx, x86::eax);
                a.ftst();
                a.fnstsw(x86::ax);
                a.mov(x86::esi, x86::eax);
                a.fxam();
                a.fnstsw(x86::ax);
                a.mov(x86::edi, x86::eax);
                a.fucomp(x86::st1);
                a.fldz();
                a.fxam();
                a.fnstsw(x86::ax);
                a.mov(x86::ebp, x86::eax);
                a.fcompp();
                storeStatus(a);
                for (const x86::Gp& reg : { x86::ebx, x86::ecx, x86::edx, x86::esi, x86::edi, x86::ebp })
                {
                    a.and_(reg, 0x7F00);
                }
            });
            expectSame("fcomi, fucomip, fcmov", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fild(input(3));
                a.fild(input(1));
                a.fcomi(x86::st1);
                a.setc(x86::bl);
                a.setz(x86::bh);
                a.fcmovb(x86::st2);
                a.fcmovnbe(x86::st1);
                a.fucomi(x86::st2);
                a.fcmove(x86::st2);
                a.fcmovu(x86::st1);
                a.fstp(x86::qword_ptr(Out));
                a.fucomip(x86::st1);
                a.fcmovnb(x86::st0);
                a.fstp(x86::qword_ptr(Out + 8));
                storeStatus(a);
            });
            // The host's transcendentals and the x87's may differ in their last bits of an
            // f64; as floats they agree.
            expectSame("fabs, fchs, fsqrt, fsin, fcos, fsincos", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fabs();
                a.fsqrt();
                a.fst(x86::qword_ptr(Out));
                a.fchs();
                a.fstp(x86::qword_ptr(Out + 8));
                a.mov(dword(Out + 16), 0x3F000000);
                a.fld(x86::dword_ptr(Out + 16));
                a.fsin();
                a.fstp(x86::dword_ptr(Out + 20));
                a.fld(x86::dword_ptr(Out + 16));
                a.fcos();
                a.fstp(x86::dword_ptr(Out + 24));
                a.fld(x86::dword_ptr(Out + 16));
                a.fsincos();
                a.fstp(x86::dword_ptr(Out + 28));
                a.fstp(x86::dword_ptr(Out + 32));
                storeStatus(a);
            });
            expectSame("fptan, fpatan, fyl2x, f2xm1, fscale", [](A& a)
            {
                x87Prologue(a);
                a.mov(dword(Out + 16), 0x3F000000);
                a.fld(x86::dword_ptr(Out + 16));
                a.fptan();
                a.fstp(x86::dword_ptr(Out + 36));
                a.fstp(x86::dword_ptr(Out + 40));
                a.fld1();
                a.fld(x86::dword_ptr(Out + 16));
                a.fpatan();
                a.fstp(x86::dword_ptr(Out + 44));
                a.fld1();
                a.fild(input(7));
                a.fabs();
                a.fyl2x();
                a.fstp(x86::dword_ptr(Out + 48));
                a.fld(x86::dword_ptr(Out + 16));
                a.f2xm1();
                a.fstp(x86::dword_ptr(Out + 52));
                a.fild(input(1));
                a.fld(x86::dword_ptr(Out + 16));
                a.fscale();
                a.fstp(x86::dword_ptr(Out + 56));
                a.fstp(x86::st0);
                storeStatus(a);
            });
            expectSame("fprem, fprem1", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(1));
                a.fild(input(0));
                a.fprem();
                a.fnstsw(x86::ax);
                a.mov(x86::ebx, x86::eax);
                a.and_(x86::ebx, 0x4700);
                a.fstp(x86::qword_ptr(Out));
                a.fild(input(5));
                a.fprem1();
                a.fnstsw(x86::ax);
                a.mov(x86::ecx, x86::eax);
                a.and_(x86::ecx, 0x4700);
                a.fstp(x86::qword_ptr(Out + 8));
                storeStatus(a);
            });
            expectSame("fbstp, fbld", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fbstp(x86::tword_ptr(Out));
                a.fild(input(3));
                a.fchs();
                a.fbstp(x86::tword_ptr(Out + 16));
                a.fbld(x86::tword_ptr(Out));
                a.fbld(x86::tword_ptr(Out + 16));
                a.fsubp(x86::st1);
                a.fstp(x86::qword_ptr(Out + 32));
                storeStatus(a);
            });
            expectSame("fnsave, frstor, fnstcw, fincstp, fdecstp", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fild(input(3));
                a.fnsave(x86::ptr(SaveArea));
                a.fld1();
                a.fnstcw(x86::word_ptr(Out));
                a.frstor(x86::ptr(SaveArea));
                a.fnstcw(x86::word_ptr(Out + 2));
                a.fincstp();
                a.fdecstp();
                a.fsubp(x86::st1);
                a.fstp(x86::qword_ptr(Out + 8));
                storeStatus(a);
            });
            expectSame("tags: ffree, ffreep, fincstp, fxam of an empty register, the tag word", [](A& a)
            {
                x87Prologue(a);
                a.fild(input(0));
                a.fldz();
                a.fld1();
                a.ffree(x86::st1);
                a.fincstp();
                a.fxam();
                a.fnstsw(x86::ax);
                a.and_(x86::eax, 0x7D00);
                a.mov(x86::word_ptr(Out), x86::ax);
                a.fdecstp();
                a.fnstenv(x86::ptr(SaveArea));
                a.mov(x86::ecx, x86::dword_ptr(SaveArea + 8));
                a.mov(x86::word_ptr(Out + 2), x86::cx);
                a.fldcw(x86::word_ptr(Control));
                // FFREEP ST(0), which AsmJit does not name.
                a.db(0xDF);
                a.db(0xC0);
                a.fnstenv(x86::ptr(SaveArea));
                a.mov(x86::ecx, x86::dword_ptr(SaveArea + 8));
                a.mov(x86::word_ptr(Out + 4), x86::cx);
                a.fldcw(x86::word_ptr(Control));
                storeStatus(a);
            });
            // PC 00, 10 and 11 by RC: arithmetic rounds once, to the precision and as RC says,
            // and stores as RC says.
            for (const std::uint32_t precision : { 0u, 2u, 3u })
            {
                for (std::uint32_t mode = 0; mode < 4; mode++)
                {
                    expectSame(std::format("arithmetic, precision {}, rounding {}", precision, mode), [precision, mode](A& a)
                    {
                        x87Prologue(a, static_cast<std::uint16_t>(0x007F | (precision << 8) | (mode << 10)));
                        a.fild(input(0));
                        a.fidiv(input(7));
                        a.fild(input(3));
                        a.fsqrt();
                        a.fmul(x86::st0, x86::st1);
                        a.fild(input(5));
                        a.fsubr(x86::st0, x86::st1);
                        a.fadd(x86::st0, x86::st2);
                        a.fst(x86::dword_ptr(Out));
                        a.fst(x86::qword_ptr(Out + 4));
                        a.fstp(x86::tword_ptr(Out + 16));
                        a.fdivp(x86::st1);
                        a.fstp(x86::tword_ptr(Out + 32));
                        storeStatus(a);
                    });
                }
            }
            expectSame("precision control at 24 bits", [](A& a)
            {
                x87Prologue(a, 0x007F);
                a.fild(input(0));
                a.fidiv(input(7));
                a.fild(input(3));
                a.fabs();
                a.fsqrt();
                a.fmul(x86::st0, x86::st1);
                a.fstp(x86::qword_ptr(Out));
                a.fstp(x86::qword_ptr(Out + 8));
                storeStatus(a);
            });
        });

        // SSE cases start from xmm0 holding EAX, ECX, EDX and EBX as floats, and xmm1 the
        // same in reverse order.
        void ssePrologue(A& a)
        {
            a.mov(dword(In), x86::eax);
            a.mov(dword(In + 4), x86::ecx);
            a.mov(dword(In + 8), x86::edx);
            a.mov(dword(In + 12), x86::ebx);
            a.xorps(x86::xmm0, x86::xmm0);
            a.xorps(x86::xmm1, x86::xmm1);
            a.cvtpi2ps(x86::xmm0, x86::qword_ptr(In));
            a.cvtpi2ps(x86::xmm1, x86::qword_ptr(In + 8));
            a.movlhps(x86::xmm0, x86::xmm1);
            a.movaps(x86::xmm1, x86::xmm0);
            a.shufps(x86::xmm1, x86::xmm0, 0x1B);
        }

        const TestCase s_SSE("Lifted SSE instructions match the host's", []
        {
            expectSame("packed arithmetic", [](A& a)
            {
                ssePrologue(a);
                a.movaps(x86::xmm2, x86::xmm1);
                a.addps(x86::xmm2, x86::xmm0);
                a.mulps(x86::xmm2, x86::xmm0);
                a.subps(x86::xmm2, x86::xmmword_ptr(Buffer));
                a.movups(x86::xmmword_ptr(Out), x86::xmm2);
                a.divps(x86::xmm2, x86::xmm1);
                a.movaps(x86::xmm3, x86::xmm0);
                a.minps(x86::xmm3, x86::xmm2);
                a.maxps(x86::xmm2, x86::xmm1);
                a.sqrtps(x86::xmm4, x86::xmm0);
                a.movups(x86::xmmword_ptr(Out + 16), x86::xmm2);
                a.movaps(x86::xmmword_ptr(Out + 32), x86::xmm3);
                a.movups(x86::xmmword_ptr(Out + 48), x86::xmm4);
            });
            expectSame("scalar arithmetic", [](A& a)
            {
                ssePrologue(a);
                a.movaps(x86::xmm2, x86::xmm1);
                a.addss(x86::xmm2, x86::xmm0);
                a.mulss(x86::xmm2, x86::xmm0);
                a.subss(x86::xmm2, x86::dword_ptr(Buffer + 4));
                a.divss(x86::xmm2, x86::xmm1);
                a.movaps(x86::xmm3, x86::xmm1);
                a.minss(x86::xmm3, x86::xmm2);
                a.maxss(x86::xmm2, x86::xmm0);
                a.sqrtss(x86::xmm0, x86::xmm1);
                a.movups(x86::xmmword_ptr(Out), x86::xmm2);
                a.movups(x86::xmmword_ptr(Out + 16), x86::xmm3);
                a.movups(x86::xmmword_ptr(Out + 32), x86::xmm0);
            });
            for (std::uint32_t half = 0; half < 2; half++)
            {
                expectSame(std::format("cmpps, cmpss, predicates {} to {}", half * 4, half * 4 + 3), [half](A& a)
                {
                    ssePrologue(a);
                    a.movaps(x86::xmm3, x86::xmmword_ptr(Buffer));
                    for (std::uint32_t predicate = half * 4; predicate < half * 4 + 4; predicate++)
                    {
                        a.movaps(x86::xmm2, x86::xmm0);
                        a.cmpps(x86::xmm2, x86::xmm1, predicate);
                        a.cmpss(x86::xmm3, x86::xmm0, predicate);
                        a.movmskps(x86::esi, x86::xmm2);
                        a.mov(x86::byte_ptr(Out + predicate), x86::si);
                    }
                    a.movups(x86::xmmword_ptr(Out + 16), x86::xmm3);
                });
            }
            // Values and flags that cross an instruction run as it is, which sees only the
            // registers it reads and writes at their homes.
            expectSame("mov eax, ebx; add eax, ecx; cvtsi2ss xmm0, edx; cmp esi, edi; cvtsi2ss xmm1, eax; lea ebx, [eax + ecx]; setb dl; mov ecx, 3", [](A& a)
            {
                ssePrologue(a);
                a.mov(x86::eax, x86::ebx);
                a.add(x86::eax, x86::ecx);
                a.cvtsi2ss(x86::xmm0, x86::edx);
                a.cmp(x86::esi, x86::edi);
                a.cvtsi2ss(x86::xmm1, x86::eax);
                a.lea(x86::ebx, x86::ptr(x86::eax, x86::ecx));
                a.setb(x86::dl);
                a.mov(x86::ecx, 3);
                a.movups(x86::xmmword_ptr(Out), x86::xmm0);
                a.movups(x86::xmmword_ptr(Out + 16), x86::xmm1);
            });
            // Instructions the host runs as its own, between selected ones that read and write
            // what they do: shifts and IMUL whose flags the next instruction overwrites, a
            // register their operations read, FNSTSW AX's half of EAX, and a string instruction.
            expectSame("cvttss2si; shl, shr, imul with dead flags; fnstsw ax; stosd", [](A& a)
            {
                ssePrologue(a);
                a.cvttss2si(x86::eax, x86::xmm0);
                a.shl(x86::eax, 3);
                a.shr(x86::ecx, 2);
                a.imul(x86::edx, x86::eax, 0x12345);
                a.xor_(x86::eax, x86::ecx);
                a.cvtsi2ss(x86::xmm1, x86::ebx);
                a.add(x86::ebx, x86::edx);
                a.mov(x86::esi, x86::eax);
                a.fninit();
                a.fnstsw(x86::ax);
                a.mov(x86::edi, Out + 32);
                a.cld();
                a.stosd();
                a.movups(x86::xmmword_ptr(Out), x86::xmm1);
            });
            expectSame("comiss, ucomiss", [](A& a)
            {
                ssePrologue(a);
                a.comiss(x86::xmm0, x86::xmm1);
                a.setc(x86::bl);
                a.setz(x86::bh);
                a.setp(x86::cl);
                a.ucomiss(x86::xmm1, x86::dword_ptr(In + 8));
            });
            for (std::uint32_t mode = 0; mode < 4; mode++)
            {
                expectSame(std::format("conversions, rounding {}", mode), [mode](A& a)
                {
                    ssePrologue(a);
                    a.cvtsi2ss(x86::xmm2, x86::ecx);
                    a.divps(x86::xmm0, x86::xmm2);
                    a.mov(dword(Out + 60), 0x1F80 | (mode << 13));
                    a.ldmxcsr(dword(Out + 60));
                    a.cvtps2pi(x86::mm0, x86::xmm0);
                    a.movq(x86::qword_ptr(Out), x86::mm0);
                    a.cvtss2si(x86::esi, x86::xmm0);
                    a.cvttss2si(x86::edi, x86::xmm0);
                    a.cvttps2pi(x86::mm1, x86::xmm0);
                    a.movq(x86::qword_ptr(Out + 8), x86::mm1);
                    a.stmxcsr(dword(Out + 16));
                    // Its exception flags, which are not kept.
                    a.and_(dword(Out + 16), ~0x3F);
                    a.mov(dword(Out + 60), 0x1F80);
                    a.ldmxcsr(dword(Out + 60));
                    a.emms();
                });
            }
            // Scalar arithmetic in each MXCSR rounding, and under DAZ and FTZ, near the least
            // normal single.
            for (const std::uint32_t mxcsr : { 0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u, 0x9F80u, 0x1FC0u, 0xFFC0u })
            {
                expectSame(std::format("scalar arithmetic, MXCSR {:04X}", mxcsr), [mxcsr](A& a)
                {
                    ssePrologue(a);
                    a.mov(dword(Out + 60), mxcsr);
                    a.ldmxcsr(dword(Out + 60));
                    a.cvtsi2ss(x86::xmm2, x86::ecx);
                    a.movss(x86::xmm3, x86::xmm0);
                    a.divss(x86::xmm3, x86::xmm2);
                    a.addss(x86::xmm3, x86::xmm1);
                    a.sqrtss(x86::xmm4, x86::xmm3);
                    a.mulss(x86::xmm4, x86::xmm0);
                    a.subss(x86::xmm4, x86::xmm3);
                    a.movss(x86::dword_ptr(Out), x86::xmm3);
                    a.movss(x86::dword_ptr(Out + 4), x86::xmm4);
                    a.mov(dword(Out + 60), 0x1F80);
                    a.ldmxcsr(dword(Out + 60));
                });
                expectSame(std::format("denormals, MXCSR {:04X}", mxcsr), [mxcsr](A& a)
                {
                    a.mov(dword(Out + 60), mxcsr);
                    a.ldmxcsr(dword(Out + 60));
                    // The least normal and a denormal, halved and doubled.
                    a.mov(dword(Out + 8), 0x00800001);
                    a.mov(dword(Out + 12), 0x3F000000);
                    a.mov(dword(Out + 16), 0x00000003);
                    a.movss(x86::xmm5, x86::dword_ptr(Out + 8));
                    a.mulss(x86::xmm5, x86::dword_ptr(Out + 12));
                    a.movss(x86::xmm6, x86::dword_ptr(Out + 16));
                    a.addss(x86::xmm6, x86::xmm6);
                    a.movss(x86::xmm7, x86::dword_ptr(Out + 8));
                    a.subss(x86::xmm7, x86::dword_ptr(Out + 16));
                    a.movss(x86::dword_ptr(Out + 20), x86::xmm5);
                    a.movss(x86::dword_ptr(Out + 24), x86::xmm6);
                    a.movss(x86::dword_ptr(Out + 28), x86::xmm7);
                    a.mov(dword(Out + 60), 0x1F80);
                    a.ldmxcsr(dword(Out + 60));
                });
            }
            expectSame("moves, logic, unpacks and shuffles", [](A& a)
            {
                a.movaps(x86::xmm0, x86::xmmword_ptr(Buffer));
                a.movups(x86::xmm1, x86::xmmword_ptr(Buffer + 20));
                a.movss(x86::xmm2, x86::dword_ptr(Buffer + 36));
                a.movss(x86::xmm2, x86::xmm1);
                a.movlps(x86::xmm2, x86::qword_ptr(Buffer + 40));
                a.movhps(x86::xmm0, x86::qword_ptr(Buffer + 48));
                a.movaps(x86::xmm3, x86::xmm1);
                a.unpcklps(x86::xmm3, x86::xmm0);
                a.unpckhps(x86::xmm1, x86::xmm2);
                a.shufps(x86::xmm2, x86::xmm0, 0x9C);
                a.movhlps(x86::xmm0, x86::xmm3);
                a.andps(x86::xmm3, x86::xmm2);
                a.andnps(x86::xmm2, x86::xmm1);
                a.orps(x86::xmm1, x86::xmm0);
                a.xorps(x86::xmm0, x86::xmm3);
                a.movaps(x86::xmmword_ptr(Out), x86::xmm0);
                a.movups(x86::xmmword_ptr(Out + 16), x86::xmm1);
                a.movups(x86::xmmword_ptr(Out + 32), x86::xmm2);
                a.movhps(x86::qword_ptr(Out + 48), x86::xmm3);
                a.movlps(x86::qword_ptr(Out + 56), x86::xmm3);
                a.movss(x86::dword_ptr(Out + 60), x86::xmm2);
                a.movmskps(x86::eax, x86::xmm3);
            });
        });

        // MMX cases start from mm0 holding memory and mm1 EAX and EBX, and leave mm0 and
        // mm1 in Out.
        void mmxCase(std::string_view name, const std::function<void(A&)>& body)
        {
            expectSame(name, [&](A& a)
            {
                a.mov(dword(In), x86::eax);
                a.mov(dword(In + 4), x86::ebx);
                a.movq(x86::mm0, x86::qword_ptr(Buffer));
                a.movq(x86::mm1, x86::qword_ptr(In));
                body(a);
                a.movq(x86::qword_ptr(Out), x86::mm0);
                a.movq(x86::qword_ptr(Out + 8), x86::mm1);
                a.emms();
            });
        }

        const TestCase s_MMX("Lifted MMX instructions match the host's", []
        {
            using Emit = asmjit::Error (A::*)(const x86::Mm&, const x86::Mm&);
            const std::pair<const char*, Emit> OperationTable[] = {
                { "paddb", &A::paddb },
                { "paddw", &A::paddw },
                { "paddd", &A::paddd },
                { "paddq", &A::paddq },
                { "paddsb", &A::paddsb },
                { "paddsw", &A::paddsw },
                { "paddusb", &A::paddusb },
                { "paddusw", &A::paddusw },
                { "psubb", &A::psubb },
                { "psubw", &A::psubw },
                { "psubd", &A::psubd },
                { "psubq", &A::psubq },
                { "psubsb", &A::psubsb },
                { "psubsw", &A::psubsw },
                { "psubusb", &A::psubusb },
                { "psubusw", &A::psubusw },
                { "pmullw", &A::pmullw },
                { "pmulhw", &A::pmulhw },
                { "pmulhuw", &A::pmulhuw },
                { "pmaddwd", &A::pmaddwd },
                { "psadbw", &A::psadbw },
                { "pavgb", &A::pavgb },
                { "pavgw", &A::pavgw },
                { "pmaxub", &A::pmaxub },
                { "pminub", &A::pminub },
                { "pmaxsw", &A::pmaxsw },
                { "pminsw", &A::pminsw },
                { "pcmpeqb", &A::pcmpeqb },
                { "pcmpeqw", &A::pcmpeqw },
                { "pcmpeqd", &A::pcmpeqd },
                { "pcmpgtb", &A::pcmpgtb },
                { "pcmpgtw", &A::pcmpgtw },
                { "pcmpgtd", &A::pcmpgtd },
                { "pand", &A::pand },
                { "por", &A::por },
                { "pxor", &A::pxor },
                { "pandn", &A::pandn },
                { "punpcklbw", &A::punpcklbw },
                { "punpcklwd", &A::punpcklwd },
                { "punpckldq", &A::punpckldq },
                { "punpckhbw", &A::punpckhbw },
                { "punpckhwd", &A::punpckhwd },
                { "punpckhdq", &A::punpckhdq },
                { "packsswb", &A::packsswb },
                { "packuswb", &A::packuswb },
                { "packssdw", &A::packssdw },
                { "psllw", &A::psllw },
                { "pslld", &A::pslld },
                { "psllq", &A::psllq },
                { "psrlw", &A::psrlw },
                { "psrld", &A::psrld },
                { "psrlq", &A::psrlq },
                { "psraw", &A::psraw },
                { "psrad", &A::psrad },
            };
            for (const auto& [name, emit] : OperationTable)
            {
                mmxCase(name, [emit](A& a)
                {
                    // The shifts' counts: ECX, and some past every width.
                    a.movd(x86::mm2, x86::ecx);
                    a.movq(x86::mm3, x86::qword_ptr(Buffer + 8));
                    (a.*emit)(x86::mm0, x86::mm1);
                    (a.*emit)(x86::mm1, x86::mm2);
                    (a.*emit)(x86::mm3, x86::mm0);
                    a.movq(x86::qword_ptr(Out + 16), x86::mm3);
                });
            }
            mmxCase("shifts by immediates and memory", [](A& a)
            {
                a.psllw(x86::mm0, 3);
                a.psrad(x86::mm1, 40);
                a.psrlq(x86::mm0, 64);
                a.psraw(x86::mm1, x86::qword_ptr(In));
                a.pslld(x86::mm0, x86::qword_ptr(In + 4));
            });
            mmxCase("pshufw, pextrw, pinsrw, movd, movq", [](A& a)
            {
                a.pshufw(x86::mm0, x86::mm1, 0x8D);
                a.pshufw(x86::mm1, x86::qword_ptr(Buffer + 8), 0x1B);
                a.pextrw(x86::esi, x86::mm0, 2);
                a.pinsrw(x86::mm1, x86::edx, 3);
                a.pinsrw(x86::mm0, x86::word_ptr(Buffer + 2), 0);
                a.movd(x86::edi, x86::mm1);
                a.movd(dword(Out + 20), x86::mm0);
                a.movd(x86::mm2, dword(Buffer + 4));
                a.movq(x86::mm3, x86::mm2);
                a.movq(x86::qword_ptr(Out + 24), x86::mm3);
            });
        });

        const TestCase s_Control("Lifted branches, calls and returns match the host's", []
        {
            expectSame("jcc, loop, jecxz", [](A& a)
            {
                asmjit::Label top = a.new_label();
                asmjit::Label skip = a.new_label();
                asmjit::Label done = a.new_label();
                a.and_(x86::ecx, 7);
                a.jecxz(done);
                a.bind(top);
                a.add(x86::ebx, x86::ecx);
                a.cmp(x86::ebx, x86::eax);
                a.jl(skip);
                a.inc(x86::edx);
                a.bind(skip);
                a.loop(top);
                a.bind(done);
            });
            expectSame("loope, loopne", [](A& a)
            {
                asmjit::Label equal = a.new_label();
                asmjit::Label differ = a.new_label();
                a.and_(x86::ecx, 7);
                a.inc(x86::ecx);
                a.mov(x86::esi, x86::ecx);
                a.bind(equal);
                a.inc(x86::ebx);
                a.cmp(x86::ebx, x86::eax);
                a.loope(equal);
                a.mov(x86::ecx, x86::esi);
                a.bind(differ);
                a.add(x86::edx, x86::ecx);
                a.test(x86::edx, 3);
                a.loopne(differ);
            });
            expectSame("call, ret, indirect", [](A& a)
            {
                asmjit::Label function = a.new_label();
                asmjit::Label over = a.new_label();
                asmjit::Label target = a.new_label();
                a.call(function);
                a.lea(x86::esi, x86::ptr(target));
                a.call(x86::esi);
                a.lea(x86::edi, x86::ptr(over));
                a.jmp(x86::edi);
                a.bind(function);
                a.add(x86::eax, 3);
                a.ret();
                a.bind(target);
                a.inc(x86::ecx);
                a.ret();
                a.bind(over);
            });
        });
    }
}
