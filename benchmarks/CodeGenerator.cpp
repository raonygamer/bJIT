#include "CodeGenerator.hpp"

#include "BenchmarkImage.hpp"

#include <asmjit/x86.h>

#include <array>
#include <random>
#include <stdexcept>
#include <string>

namespace bjit::benchmarks
{
    namespace
    {
        using namespace asmjit;

        constexpr guest::Address MicroData = BenchmarkImage::DataAddress; ///< The micro kernels' half of the working area.
        constexpr std::uint32_t HalfBytes = BenchmarkImage::DataSize / 2; ///< The bytes of each half.
        constexpr std::uint32_t HalfDwords = HalfBytes / 4;               ///< The dwords of each half.
        constexpr guest::Address MacroData = MicroData + HalfBytes;       ///< The macro program's half of the working area.
        constexpr std::uint32_t MacroMask = HalfDwords - 1;               ///< Keeps a dword index within a half.
        constexpr std::uint32_t TableEntries = 256;                       ///< The entries of each table of callees.

        /// Addresses a dword of an array at a fixed address.
        ///
        /// @param base The array's address.
        /// @param index The register holding the dword's index.
        /// @return The operand.
        x86::Mem Dword(guest::Address base, const x86::Gp& index)
        {
            return x86::ptr_abs(base, index, 2, 4);
        }

        /// Fails generation where asmjit did.
        ///
        /// @param error What asmjit returned.
        /// @note Throws std::runtime_error for any error.
        void Check(asmjit::Error error)
        {
            if (error != asmjit::Error::kOk)
            {
                throw std::runtime_error("asmjit failed: " + std::to_string(static_cast<std::uint32_t>(error)));
            }
        }

        /// Emits the kernels' and the macro program's parts, making its random choices from one
        /// seed.
        class Generator
        {
        public:
            /// Makes a generator that emits into an assembler.
            ///
            /// @param assembler The assembler emitted into, which outlives the generator.
            /// @param seed The seed of every random choice.
            Generator(x86::Assembler& assembler, std::uint32_t seed) :
                a(assembler),
                random(seed)
            {
            }

            /// Saves the registers callees keep, and loads the count into ECX.
            void Enter()
            {
                a.push(x86::ebx);
                a.push(x86::esi);
                a.push(x86::edi);
                a.push(x86::ebp);
                a.mov(x86::ecx, x86::dword_ptr(x86::esp, 20));
                a.xor_(x86::ebx, x86::ebx);
                a.cld();
            }

            /// Returns EBX, restoring the registers Enter saved.
            void Leave()
            {
                a.mov(x86::eax, x86::ebx);
                a.pop(x86::ebp);
                a.pop(x86::edi);
                a.pop(x86::esi);
                a.pop(x86::ebx);
                a.ret();
            }

            /// Emits a kernel: Enter, a loop that runs its body once per count, and Leave. The
            /// body starts with EAX 1, EDI 12345 and ESI and EBX 0, and must keep ECX, the count.
            ///
            /// @tparam Body The emitter's type, callable with no arguments.
            /// @param body Emits the loop's body.
            /// @return The kernel's entry.
            template <typename Body>
            Label Kernel(Body body)
            {
                const Label entry = a.new_label();
                const Label loop = a.new_label();
                a.align(AlignMode::kCode, 16);
                a.bind(entry);
                Enter();
                a.mov(x86::eax, 1);
                a.mov(x86::edi, 12345);
                a.xor_(x86::esi, x86::esi);
                a.align(AlignMode::kCode, 16);
                a.bind(loop);
                body();
                a.dec(x86::ecx);
                a.jnz(loop);
                Leave();
                return entry;
            }

            /// Emits a small function, lea eax, [eax + add]; ret.
            ///
            /// @param add What the function adds to EAX.
            /// @return The function's entry.
            Label Small(std::int32_t add)
            {
                const Label entry = a.new_label();
                a.align(AlignMode::kCode, 16);
                a.bind(entry);
                a.lea(x86::eax, x86::ptr(x86::eax, add));
                a.ret();
                return entry;
            }

            /// A loop of calls to @p target, each with EBX in EAX, adding the result to EBX.
            ///
            /// @param target The function called.
            /// @return The kernel's entry.
            Label Caller(Label target)
            {
                return Kernel([&]
                {
                    a.mov(x86::eax, x86::ebx);
                    a.call(target);
                    a.add(x86::ebx, x86::eax);
                });
            }

            /// Adds a table of code addresses, which EmitTables emits.
            ///
            /// @param entries The addresses, in order.
            /// @return Where the table will be.
            Label Table(std::vector<Label> entries)
            {
                const Label label = a.new_label();
                tables.push_back({ label, std::move(entries) });
                return label;
            }

            /// Emits the tables added since it last ran, aligned to dwords.
            void EmitTables()
            {
                for (const PendingTable& table : tables)
                {
                    a.align(AlignMode::kData, 4);
                    a.bind(table.Target);
                    for (const Label& entry : table.Entries)
                    {
                        a.embed_label(entry, 4);
                    }
                }
                tables.clear();
            }

            /// A random function of the macro program, which may call @p callees directly and
            /// through @p calleeTable. Takes and returns EAX; keeps EBX, ESI, EDI and EBP.
            ///
            /// @param entry The function's entry, bound here.
            /// @param callees The functions it may call directly; it calls none where empty.
            /// @param calleeTable A table of TableEntries functions it may call through.
            void Function(Label entry, const std::vector<Label>& callees, Label calleeTable)
            {
                a.align(AlignMode::kCode, 16);
                a.bind(entry);
                a.push(x86::ebx);
                a.push(x86::esi);
                a.push(x86::edi);
                a.push(x86::ebp);
                a.mov(x86::ebx, x86::eax);
                a.lea(x86::esi, x86::ptr(x86::eax, static_cast<std::int32_t>(Next())));
                a.mov(x86::edi, x86::eax);
                a.xor_(x86::edx, x86::edx);
                const std::uint32_t blocks = Pick(3, 10);
                std::uint32_t calls = 0;
                for (std::uint32_t block = 0; block < blocks; block++)
                {
                    const std::uint32_t kind = Pick(0, 13);
                    if ((kind == 12 || kind == 13) && !callees.empty() && calls < 2)
                    {
                        calls++;
                        if (kind == 12)
                        {
                            a.call(callees[Pick(0, static_cast<std::uint32_t>(callees.size()) - 1)]);
                        }
                        else
                        {
                            a.mov(x86::edx, x86::eax);
                            a.and_(x86::edx, TableEntries - 1);
                            a.call(x86::ptr(calleeTable, x86::edx, 2, 0, 4));
                        }
                        a.add(x86::ebx, x86::eax);
                        continue;
                    }
                    switch (kind % 12)
                    {
                    case 0:
                    case 1:
                        Alu(Pick(4, 16));
                        break;
                    case 2:
                        Flags();
                        break;
                    case 3:
                    case 4:
                        MemoryLoop(Pick(0, 3));
                        break;
                    case 5:
                        Branches();
                        break;
                    case 6:
                        JumpTable();
                        break;
                    case 7:
                        Frame();
                        break;
                    case 8:
                        String();
                        break;
                    case 9:
                        SSE();
                        break;
                    case 10:
                        X87();
                        break;
                    default:
                        DivideAndBytes();
                        break;
                    }
                }
                a.add(x86::eax, x86::ebx);
                a.xor_(x86::eax, x86::esi);
                a.add(x86::eax, x86::edi);
                a.pop(x86::ebp);
                a.pop(x86::edi);
                a.pop(x86::esi);
                a.pop(x86::ebx);
                a.ret();
            }

            /// Picks a random number in a range, with every number as likely.
            ///
            /// @param least The least number picked.
            /// @param most The greatest number picked.
            /// @return The number.
            std::uint32_t Pick(std::uint32_t least, std::uint32_t most)
            {
                return std::uniform_int_distribution<std::uint32_t>(least, most)(random);
            }

            /// @return A random dword.
            std::uint32_t Next()
            {
                return random();
            }

        private:
            /// A table added and not yet emitted.
            struct PendingTable
            {
                Label Target;               ///< Where the table goes.
                std::vector<Label> Entries; ///< The code addresses it holds.
            };

            /// @return A random register of the ones a function's blocks work on.
            const x86::Gp& PickWorkRegister()
            {
                static const std::array<x86::Gp, 5> Registers = { x86::eax, x86::ebx, x86::esi, x86::edi, x86::edx };
                return Registers[Pick(0, static_cast<std::uint32_t>(Registers.size()) - 1)];
            }

            /// @return A random condition.
            x86::CondCode Condition()
            {
                static constexpr std::array<x86::CondCode, 8> Conditions = { x86::CondCode::kZero, x86::CondCode::kNotZero, x86::CondCode::kC, x86::CondCode::kNC, x86::CondCode::kS, x86::CondCode::kL, x86::CondCode::kG, x86::CondCode::kBE };
                return Conditions[Pick(0, static_cast<std::uint32_t>(Conditions.size()) - 1)];
            }

            /// Emits random arithmetic, logic and shifts on the work registers.
            ///
            /// @param count How many instructions.
            void Alu(std::uint32_t count)
            {
                for (std::uint32_t operation = 0; operation < count; operation++)
                {
                    const x86::Gp& left = PickWorkRegister();
                    const x86::Gp& right = PickWorkRegister();
                    switch (Pick(0, 13))
                    {
                    case 0:
                        a.add(left, right);
                        break;
                    case 1:
                        a.sub(left, right);
                        break;
                    case 2:
                        a.xor_(left, right);
                        break;
                    case 3:
                        a.and_(left, static_cast<std::int32_t>(Next() | 0x0F0F0F0F));
                        break;
                    case 4:
                        a.or_(left, right);
                        break;
                    case 5:
                        a.imul(left, right, static_cast<std::int32_t>(Next() | 1));
                        break;
                    case 6:
                        a.shl(left, Pick(1, 7));
                        break;
                    case 7:
                        a.shr(left, Pick(1, 7));
                        break;
                    case 8:
                        a.ror(left, Pick(1, 31));
                        break;
                    case 9:
                        a.lea(left, x86::ptr(left, right, Pick(0, 3), static_cast<std::int32_t>(Next() & 0xFFFF)));
                        break;
                    case 10:
                        a.neg(left);
                        break;
                    case 11:
                        a.not_(left);
                        break;
                    case 12:
                        a.inc(left);
                        break;
                    default:
                        a.add(left, static_cast<std::int32_t>(Next()));
                        break;
                    }
                }
            }

            /// Emits instructions that read the flags: setcc, adc, sbb and cmovcc.
            void Flags()
            {
                a.cmp(PickWorkRegister(), PickWorkRegister());
                a.set(Condition(), x86::dl);
                a.movzx(x86::edx, x86::dl);
                a.add(x86::eax, x86::edx);
                a.cmp(x86::esi, x86::edi);
                a.adc(x86::eax, static_cast<std::int32_t>(Next() & 0xFF));
                a.sbb(x86::ebx, x86::edx);
                a.cmp(PickWorkRegister(), PickWorkRegister());
                a.cmov(Condition(), x86::eax, x86::esi);
            }

            /// A loop over the working area: sequential, strided by a cache line or by a
            /// page and more, or at random places.
            ///
            /// @param pattern Which of them, from 0 to 3 in that order.
            void MemoryLoop(std::uint32_t pattern)
            {
                const Label loop = a.new_label();
                a.mov(x86::ecx, Pick(4, 48));
                a.mov(x86::edi, x86::eax);
                a.and_(x86::edi, MacroMask);
                a.bind(loop);
                const x86::Gp& index = pattern == 3 ? x86::esi : x86::edi;
                if (pattern == 3)
                {
                    a.imul(x86::edi, x86::edi, 1664525);
                    a.add(x86::edi, 1013904223);
                    a.mov(x86::esi, x86::edi);
                    a.shr(x86::esi, 9);
                    a.and_(x86::esi, MacroMask);
                }
                a.mov(x86::edx, Dword(MacroData, index));
                a.add(x86::eax, x86::edx);
                a.xor_(Dword(MacroData, index), x86::eax);
                if (pattern != 3)
                {
                    static constexpr std::array<std::int32_t, 3> Steps = { 1, 16, 1031 };
                    a.add(x86::edi, Steps[pattern]);
                    a.and_(x86::edi, MacroMask);
                }
                a.rol(x86::eax, 3);
                a.dec(x86::ecx);
                a.jnz(loop);
            }

            /// Emits a branch on a random bit to one of two runs of random arithmetic.
            void Branches()
            {
                const Label otherwise = a.new_label();
                const Label end = a.new_label();
                a.test(PickWorkRegister(), 1u << Pick(0, 31));
                a.j(Condition(), otherwise);
                Alu(Pick(2, 5));
                a.jmp(end);
                a.bind(otherwise);
                Alu(Pick(2, 5));
                a.bind(end);
            }

            /// Emits a jump through a table to one of 8 cases of random arithmetic.
            void JumpTable()
            {
                std::vector<Label> cases;
                const Label end = a.new_label();
                for (std::uint32_t index = 0; index < 8; index++)
                {
                    cases.push_back(a.new_label());
                }
                const Label caseTable = Table(cases);
                a.mov(x86::edx, PickWorkRegister());
                a.shr(x86::edx, Pick(0, 20));
                a.and_(x86::edx, 7);
                a.jmp(x86::ptr(caseTable, x86::edx, 2, 0, 4));
                for (const Label& label : cases)
                {
                    a.bind(label);
                    Alu(Pick(1, 3));
                    a.jmp(end);
                }
                a.bind(end);
            }

            /// Emits a stack frame of 32 bytes, with registers stored and loaded in it.
            void Frame()
            {
                a.push(x86::ebp);
                a.mov(x86::ebp, x86::esp);
                a.sub(x86::esp, 32);
                a.mov(x86::dword_ptr(x86::ebp, -4), x86::eax);
                a.mov(x86::dword_ptr(x86::ebp, -8), x86::ebx);
                a.mov(x86::dword_ptr(x86::ebp, -12), x86::esi);
                Alu(Pick(1, 4));
                a.add(x86::eax, x86::dword_ptr(x86::ebp, -8));
                a.xor_(x86::ebx, x86::dword_ptr(x86::ebp, -4));
                a.sub(x86::esi, x86::dword_ptr(x86::ebp, -12));
                a.mov(x86::esp, x86::ebp);
                a.pop(x86::ebp);
            }

            /// rep movsd or rep stosd of a few dwords, from the first half of the macro
            /// program's area to its second.
            void String()
            {
                a.mov(x86::edx, x86::eax);
                a.and_(x86::edx, HalfDwords / 2 - 64);
                a.lea(x86::esi, Dword(MacroData, x86::edx));
                a.lea(x86::edi, x86::ptr(x86::esi, static_cast<std::int32_t>(HalfBytes / 2)));
                a.push(x86::ecx);
                a.mov(x86::ecx, Pick(4, 48));
                a.embed_uint8(0xF3);
                a.embed_uint8(Pick(0, 1) == 0 ? 0xA5 : 0xAB);
                a.pop(x86::ecx);
            }

            /// Emits scalar single-precision conversions, multiply, add and square root.
            void SSE()
            {
                a.cvtsi2ss(x86::xmm0, x86::eax);
                a.cvtsi2ss(x86::xmm1, x86::ebx);
                a.mulss(x86::xmm0, x86::xmm1);
                a.addss(x86::xmm0, x86::xmm1);
                a.sqrtss(x86::xmm0, x86::xmm0);
                a.cvttss2si(x86::edx, x86::xmm0);
                a.xor_(x86::eax, x86::edx);
            }

            /// Emits x87 loads, a multiply, a square root and a store through the stack.
            void X87()
            {
                a.push(x86::eax);
                // fild dword [esp]; fld st0; fmulp st1; fsqrt; fistp dword [esp]
                for (const std::uint8_t byte : { 0xDB, 0x04, 0x24, 0xD9, 0xC0, 0xDE, 0xC9, 0xD9, 0xFA, 0xDB, 0x1C, 0x24 })
                {
                    a.embed_uint8(byte);
                }
                a.pop(x86::edx);
                a.add(x86::esi, x86::edx);
            }

            /// Emits an unsigned divide and arithmetic on byte and word registers.
            void DivideAndBytes()
            {
                a.mov(x86::ecx, x86::ebx);
                a.or_(x86::ecx, 1);
                a.xor_(x86::edx, x86::edx);
                a.div(x86::edx, x86::eax, x86::ecx);
                a.add(x86::esi, x86::edx);
                a.movzx(x86::edx, x86::al);
                a.add(x86::bl, x86::dl);
                a.mov(x86::dx, x86::si);
                a.add(x86::di, x86::dx);
                a.movsx(x86::edx, x86::bh);
                a.xor_(x86::eax, x86::edx);
            }

            x86::Assembler& a;                ///< The assembler emitted into.
            std::mt19937 random;              ///< The source of every random choice.
            std::vector<PendingTable> tables; ///< The tables EmitTables is to emit.
        };
    }

    Program Generate(std::uint32_t functions, std::uint32_t seed)
    {
        CodeHolder code;
        Check(code.init(Environment(Arch::kX86), BenchmarkImage::TextAddress));
        x86::Assembler a(&code);
        Generator generator(a, seed);
        Program program;
        std::vector<std::pair<guest::Address*, Label>> named;

        named.push_back({ &program.ALU, generator.Kernel([&]
        {
            a.imul(x86::eax, x86::eax, 1664525);
            a.add(x86::eax, 1013904223);
            a.mov(x86::edx, x86::eax);
            a.shr(x86::edx, 13);
            a.xor_(x86::eax, x86::edx);
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.MemorySequential, generator.Kernel([&]
        {
            a.add(x86::ebx, Dword(MicroData, x86::esi));
            a.add(x86::ebx, x86::esi);
            a.inc(x86::esi);
            a.and_(x86::esi, (1u << 20) - 1);
        }) });
        named.push_back({ &program.Globals, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::dword_ptr(MicroData + 0x514));
            a.mov(x86::edi, x86::dword_ptr(MicroData + 0x520));
            a.mov(x86::esi, x86::dword_ptr(MicroData + 0x528));
            a.add(x86::edx, x86::edi);
            a.add(x86::esi, x86::ecx);
            a.add(x86::ebx, x86::edx);
            a.add(x86::ebx, x86::esi);
        }) });
        named.push_back({ &program.MemoryCounter, generator.Kernel([&]
        {
            const Label nonzero = a.new_label();
            a.push(x86::ecx);
            a.mov(x86::edx, x86::esp);
            a.dec(x86::dword_ptr(x86::edx));
            a.jnz(nonzero);
            a.add(x86::ebx, x86::ecx);
            a.bind(nonzero);
            a.pop(x86::edx);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ShortCounter, generator.Kernel([&]
        {
            const auto active = a.new_label();
            a.push(x86::ecx);
            a.mov(x86::edx, x86::esp);
            a.dec(x86::word_ptr(x86::edx));
            a.movzx(x86::eax, x86::word_ptr(x86::edx));
            a.jnz(active);
            a.add(x86::ebx, x86::ecx);
            a.bind(active);
            a.pop(x86::edx);
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.ByteCounter, generator.Kernel([&]
        {
            a.inc(x86::bl);
            a.seto(x86::al);
            a.movzx(x86::eax, x86::al);
            a.xor_(x86::ebx, x86::eax);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ByteCompare, generator.Kernel([&]
        {
            a.cmp(x86::cl, 0x15);
            a.lahf();
            a.movzx(x86::edx, x86::ah);
            a.and_(x86::edx, 16);
            a.add(x86::ebx, x86::edx);
            a.cmp(x86::bl, x86::ch);
            a.lahf();
            a.movzx(x86::edx, x86::ah);
            a.and_(x86::edx, 16);
            a.add(x86::ebx, x86::edx);
            a.xor_(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ClearSelect, generator.Kernel([&]
        {
            a.xor_(x86::edx, x86::edx);
            a.cmp(x86::ebx, x86::ecx);
            a.setb(x86::dl);
            a.xor_(x86::eax, x86::eax);
            a.test(x86::cl, 4);
            a.setnz(x86::al);
            a.add(x86::ebx, x86::edx);
            a.xor_(x86::ebx, x86::eax);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ShuffleAxes, generator.Kernel([&]
        {
            a.movd(x86::xmm0, x86::ecx);
            a.movd(x86::xmm1, x86::ebx);
            a.unpcklps(x86::xmm0, x86::xmm1);
            a.unpcklps(x86::xmm1, x86::xmm0);
            a.shufps(x86::xmm0, x86::xmm0, 0xC9);
            a.shufps(x86::xmm1, x86::xmm1, 0xD2);
            a.movaps(x86::xmm2, x86::xmm0);
            a.shufps(x86::xmm2, x86::xmm0, 0xC9);
            a.movaps(x86::xmm3, x86::xmm1);
            a.shufps(x86::xmm3, x86::xmm1, 0xD2);
            a.xorps(x86::xmm0, x86::xmm3);
            a.xorps(x86::xmm1, x86::xmm2);
            a.movd(x86::eax, x86::xmm0);
            a.add(x86::ebx, x86::eax);
            a.shufps(x86::xmm1, x86::xmm1, 0x55);
            a.movd(x86::eax, x86::xmm1);
            a.xor_(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.JoinSelect, generator.Kernel([&]
        {
            const Label first = a.new_label();
            const Label second = a.new_label();
            a.test(x86::cl, 2);
            a.jz(first);
            a.mov(x86::ebx, x86::ecx);
            a.bind(first);
            a.cmp(x86::ebx, x86::ecx);
            a.jbe(second);
            a.mov(x86::ebx, 123);
            a.bind(second);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.GuardLoad, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.push(x86::ecx);
            a.test(x86::cl, 4);
            a.jz(skip);
            a.mov(x86::eax, x86::dword_ptr(x86::esp));
            a.bind(skip);
            a.add(x86::ebx, x86::eax);
            a.pop(x86::edx);
        }) });
        named.push_back({ &program.GuardStore, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, MicroData + HalfBytes - 16);
            a.mov(x86::eax, x86::ecx);
            a.and_(x86::eax, 1);
            a.cvtsi2ss(x86::xmm0, x86::eax);
            a.xorps(x86::xmm1, x86::xmm1);
            a.movss(x86::dword_ptr(x86::edx), x86::xmm1);
            a.comiss(x86::xmm0, x86::xmm1);
            a.jbe(skip);
            a.movss(x86::dword_ptr(x86::edx), x86::xmm0);
            a.bind(skip);
            a.add(x86::ebx, x86::dword_ptr(x86::edx));
        }) });
        named.push_back({ &program.UnsignedFloat, generator.Kernel([&]
        {
            const Label done = a.new_label();
            a.push(0x4f800000);
            a.imul(x86::edx, x86::ecx, 0x45d9f3b);
            a.test(x86::edx, x86::edx);
            a.push(x86::edx);
            a.fild(x86::dword_ptr(x86::esp));
            a.jge(done);
            a.fadd(x86::dword_ptr(x86::esp, 4));
            a.bind(done);
            a.fstp(x86::dword_ptr(x86::esp));
            a.pop(x86::edx);
            a.pop(x86::eax);
            a.add(x86::ebx, x86::edx);
        }) });
        {
            const auto entry = a.new_label();
            const auto loop = a.new_label();
            const auto nodes = std::array{ a.new_label(), a.new_label(), a.new_label(), a.new_label() };
            for (unsigned i = 0; i < nodes.size(); ++i)
            {
                a.align(AlignMode::kData, 16);
                a.bind(nodes[i]);
                a.embed_uint32(i);
                a.embed_uint32(i + 1);
                a.embed_uint32(0);
                a.embed_label(nodes[(i + 1) % nodes.size()], 4);
            }
            named.push_back({ &program.FieldChain, entry });
            a.align(AlignMode::kCode, 16);
            a.bind(entry);
            generator.Enter();
            a.lea(x86::edx, x86::ptr(nodes.front()));
            a.bind(loop);
            a.add(x86::ebx, x86::dword_ptr(x86::edx, 4));
            a.mov(x86::edx, x86::dword_ptr(x86::edx, 12));
            a.dec(x86::ecx);
            a.jnz(loop);
            generator.Leave();
        }
        const Label truncate = a.new_label();
        a.bind(truncate);
        a.lea(x86::esp, x86::ptr(x86::esp, -8));
        a.fisttp(x86::qword_ptr(x86::esp));
        a.pop(x86::eax);
        a.pop(x86::edx);
        a.ret();
        named.push_back({ &program.TruncateTarget, truncate });
        named.push_back({ &program.TruncateCall, generator.Kernel([&]
        {
            a.imul(x86::edx, x86::ecx, 0x45d9f3b);
            a.push(x86::edx);
            a.fild(x86::dword_ptr(x86::esp));
            a.pop(x86::eax);
            a.call(truncate);
            a.add(x86::ebx, x86::eax);
            a.xor_(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ConditionalSum, generator.Kernel([&]
        {
            const Label first = a.new_label();
            const Label second = a.new_label();
            a.test(x86::cl, 2);
            a.jz(first);
            a.add(x86::ebx, x86::ecx);
            a.bind(first);
            a.cmp(x86::ebx, x86::ecx);
            a.jbe(second);
            a.inc(x86::ebx);
            a.bind(second);
            a.add(x86::ebx, x86::ecx);
        }) });
        const Label getter = a.new_label();
        a.bind(getter);
        a.mov(x86::eax, x86::dword_ptr(x86::esp, 4));
        a.ret();
        named.push_back({ &program.GetterCall, generator.Kernel([&]
        {
            a.push(x86::ecx);
            a.call(getter);
            a.pop(x86::edx);
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.SignGuard, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.imul(x86::edx, x86::ecx, 0x10000001);
            a.test(x86::edx, x86::edx);
            a.jl(skip);
            a.add(x86::ebx, x86::edx);
            a.xor_(x86::ebx, x86::ecx);
            a.bind(skip);
        }) });
        named.push_back({ &program.GuardedGlobals, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, x86::dword_ptr(MicroData + 0x514));
            a.test(x86::cl, 31);
            a.jz(skip);
            a.add(x86::edx, x86::dword_ptr(MicroData + 0x520));
            a.add(x86::edx, x86::dword_ptr(MicroData + 0x1520));
            a.add(x86::edx, x86::dword_ptr(MicroData + 0x2520));
            a.add(x86::ebx, x86::ecx);
            a.bind(skip);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.GlobalCounter, generator.Kernel([&]
        {
            const auto counter = x86::word_ptr(MicroData + HalfBytes - 32);
            a.mov(counter, x86::cx);
            a.inc(counter);
            a.movzx(x86::edx, counter);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.FieldOffsets, generator.Kernel([&]
        {
            a.lea(x86::edx, x86::ptr(x86::ecx, 0x31abc));
            a.lea(x86::edi, x86::ptr(x86::edx, -0x29000));
            a.lea(x86::esi, x86::ptr(x86::edi, 0x24304));
            a.add(x86::ebx, x86::edx);
            a.xor_(x86::ebx, x86::edi);
            a.add(x86::ebx, x86::esi);
        }) });
        const Label offsets = a.new_label();
        a.align(AlignMode::kData, 4);
        a.bind(offsets);
        for (unsigned i = 0; i < 16; ++i)
            a.embed_uint32(i * 3 + 1);
        named.push_back({ &program.TableOffsets, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 7);
            a.mov(x86::esi, x86::ptr(offsets, x86::edx, 2, 0, 4));
            a.mov(x86::edi, x86::ptr(offsets, x86::edx, 2, 32, 4));
            a.add(x86::ebx, x86::esi);
            a.xor_(x86::ebx, x86::edi);
        }) });
        named.push_back({ &program.TableAddress, generator.Kernel([&]
        {
            a.lea(x86::edx, x86::ptr(offsets));
            a.mov(x86::esi, x86::ecx);
            a.and_(x86::esi, 7);
            const auto field = x86::dword_ptr(x86::edx, x86::esi, 2, 4);
            a.mov(x86::eax, field);
            a.lea(x86::edi, field);
            a.sub(x86::edi, x86::edx);
            a.add(x86::ebx, x86::eax);
            a.xor_(x86::ebx, x86::edi);
        }) });
        // The second pointer either matches the first or starts one dword later.
        for (const bool equal : { true, false })
        {
            named.push_back({ equal ? &program.EqualBytes : &program.DifferentBytes, generator.Kernel([&]
            {
                const auto done = a.new_label();
                a.mov(x86::edx, x86::ecx);
                a.lea(x86::esi, x86::ptr(offsets));
                a.lea(x86::edi, x86::ptr(offsets, equal ? 0 : 4));
                a.mov(x86::ecx, 9);
                a.rep().cmpsb();
                a.jz(done);
                a.inc(x86::ebx);
                a.bind(done);
                a.lea(x86::ebx, x86::ptr(x86::ebx, x86::ecx, 0, 1));
                a.mov(x86::ecx, x86::edx);
            }) });
        }
        named.push_back({ &program.MemoryRandom, generator.Kernel([&]
        {
            a.imul(x86::edi, x86::edi, 1664525);
            a.add(x86::edi, 1013904223);
            a.mov(x86::edx, x86::edi);
            a.shr(x86::edx, 10);
            a.and_(x86::edx, HalfDwords - 1);
            a.add(x86::ebx, Dword(MicroData, x86::edx));
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.Branches, generator.Kernel([&]
        {
            const Label otherwise = a.new_label();
            const Label end = a.new_label();
            a.imul(x86::edi, x86::edi, 1664525);
            a.add(x86::edi, 1013904223);
            a.test(x86::edi, 0x10000);
            a.jz(otherwise);
            a.add(x86::ebx, 3);
            a.jmp(end);
            a.bind(otherwise);
            a.xor_(x86::ebx, 0x55);
            a.bind(end);
        }) });
        named.push_back({ &program.IntegerGuards, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.test(x86::edx, x86::edx);
            a.jz(skip);
            a.cmp(x86::edx, 63);
            a.jz(skip);
            a.cmp(x86::edx, x86::eax);
            a.jz(skip);
            a.add(x86::ebx, x86::edx);
            a.bind(skip);
        }) });
        named.push_back({ &program.ShiftFlags, generator.Kernel([&]
        {
            a.shl(x86::ebx, 1);
            a.seto(x86::al);
            a.adc(x86::ebx, x86::ecx);
            a.movzx(x86::eax, x86::al);
            a.xor_(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.ShiftCarry, generator.Kernel([&]
        {
            a.mov(x86::edx, 0x89221133);
            a.clc();
            a.shl(x86::edx, x86::cl);
            a.adc(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.BitMask, generator.Kernel([&]
        {
            a.mov(x86::edx, 1);
            a.shl(x86::edx, x86::cl);
            a.mov(x86::esi, x86::edi);
            a.shr(x86::esi, x86::cl);
            a.or_(x86::esi, x86::edx);
            a.add(x86::ebx, x86::esi);
        }) });
        named.push_back({ &program.ByteBounds, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.cmp(x86::cl, 3);
            a.jb(skip);
            a.cmp(x86::cl, -4);
            a.jl(skip);
            a.cmp(x86::ch, 3);
            a.je(skip);
            a.add(x86::ebx, x86::ecx);
            a.bind(skip);
        }) });
        named.push_back({ &program.StackPairs, generator.Kernel([&]
        {
            a.push(x86::ebx);
            a.push(x86::ecx);
            a.push(x86::esi);
            a.push(x86::edi);
            a.mov(x86::edx, x86::dword_ptr(x86::esp, 8));
            a.pop(x86::esi);
            a.pop(x86::edi);
            a.pop(x86::ecx);
            a.pop(x86::ebx);
            a.add(x86::ebx, x86::edx);
            a.add(x86::ebx, x86::esi);
        }) });
        named.push_back({ &program.ByteMasks, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.not_(x86::dl);
            a.and_(x86::dl, 7);
            a.or_(x86::dh, 0x40);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ByteFlags, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.xor_(x86::dl, x86::dl);
            a.mov(x86::dh, 1);
            a.add(x86::ebx, x86::edx);
            a.test(x86::ch, 0x44);
            a.setnz(x86::dl);
            a.test(x86::cl, x86::cl);
            a.sets(x86::dh);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.Cases, generator.Kernel([&]
        {
            const auto hit = a.new_label();
            const auto done = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 15);
            a.sub(x86::edx, 3);
            a.jz(hit);
            for (int i = 0; i < 4; ++i)
            {
                a.dec(x86::edx);
                a.jz(hit);
            }
            a.add(x86::ebx, 2);
            a.jmp(done);
            a.bind(hit);
            a.add(x86::ebx, 1);
            a.bind(done);
        }) });
        named.push_back({ &program.Positive, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.sub(x86::edx, 2);
            a.test(x86::edx, x86::edx);
            a.mov(x86::esi, x86::edx);
            a.jle(skip);
            a.test(x86::esi, 7);
            a.jbe(skip);
            a.add(x86::ebx, x86::edx);
            a.bind(skip);
        }) });
        named.push_back({ &program.RangeGuards, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.cmp(x86::edx, 2);
            a.jb(skip);
            a.cmp(x86::edx, 61);
            a.jg(skip);
            a.add(x86::ebx, x86::edx);
            a.bind(skip);
        }) });
        named.push_back({ &program.Scheduled, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.test(x86::edx, x86::edx);
            a.lea(x86::esi, x86::ptr(x86::edx, 1));
            a.jz(skip);
            a.test(x86::edx, 32);
            a.mov(x86::edi, x86::esi);
            a.jnz(skip);
            a.cmp(x86::edi, 16);
            a.mov(x86::esi, x86::ebx);
            a.jz(skip);
            a.add(x86::esi, x86::edi);
            a.mov(x86::ebx, x86::esi);
            a.bind(skip);
        }) });
        named.push_back({ &program.ScheduledRange, generator.Kernel([&]
        {
            const auto skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.cmp(x86::edx, 2);
            a.lea(x86::esi, x86::ptr(x86::edx, 1));
            a.jb(skip);
            a.cmp(x86::esi, 62);
            a.mov(x86::esi, x86::ebx);
            a.jg(skip);
            a.add(x86::ebx, x86::edx);
            a.bind(skip);
        }) });
        named.push_back({ &program.ScheduledSelect, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.cmp(x86::edx, 32);
            a.mov(x86::esi, 32);
            a.cmovb(x86::esi, x86::edx);
            a.test(x86::edx, 4);
            a.lea(x86::edi, x86::ptr(x86::esi, 1));
            a.setnz(x86::dl);
            a.movzx(x86::edx, x86::dl);
            a.add(x86::ebx, x86::edi);
            a.xor_(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.CountSelect, generator.Kernel([&]
        {
            const auto loop = a.new_label();
            a.xor_(x86::esi, x86::esi);
            a.xor_(x86::edx, x86::edx);
            a.bind(loop);
            a.cmp(x86::edx, x86::esi);
            a.cmovb(x86::edx, x86::esi);
            a.inc(x86::esi);
            a.cmp(x86::esi, 32);
            a.jl(loop);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.CountScalar, generator.Kernel([&]
        {
            const auto loop = a.new_label();
            const auto done = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.cvtsi2ss(x86::xmm2, x86::edx);
            a.xorps(x86::xmm0, x86::xmm0);
            a.push(0x3f800000);
            a.xor_(x86::esi, x86::esi);
            a.bind(loop);
            a.movss(x86::xmm1, x86::dword_ptr(x86::esp));
            a.addss(x86::xmm0, x86::xmm1);
            a.comiss(x86::xmm2, x86::xmm0);
            a.jb(done);
            a.inc(x86::esi);
            a.cmp(x86::esi, 32);
            a.jl(loop);
            a.bind(done);
            a.pop(x86::edx);
            a.cvttss2si(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.CountSearch, generator.Kernel([&]
        {
            const auto loop = a.new_label();
            const auto found = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 63);
            a.push(x86::edx);
            a.xor_(x86::esi, x86::esi);
            a.bind(loop);
            a.cmp(x86::dword_ptr(x86::esp), x86::esi);
            a.je(found);
            a.inc(x86::esi);
            a.cmp(x86::esi, 32);
            a.jl(loop);
            a.bind(found);
            a.pop(x86::edx);
            a.add(x86::ebx, x86::esi);
        }) });
        const auto countUp = [&](guest::Address& address, bool memory)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                const auto loop = a.new_label();
                if (memory)
                    a.push(32);
                a.xor_(x86::esi, x86::esi);
                a.bind(loop);
                a.add(x86::ebx, x86::esi);
                a.inc(x86::esi);
                if (memory)
                    a.cmp(x86::si, x86::word_ptr(x86::esp));
                else
                    a.cmp(x86::esi, 32);
                a.jl(loop);
                if (memory)
                    a.pop(x86::edx);
            }) });
        };
        countUp(program.CountUp, false);
        countUp(program.MemoryLimit, true);
        named.push_back({ &program.IndexedLoop, generator.Kernel([&]
        {
            const auto loop = a.new_label();
            a.xor_(x86::esi, x86::esi);
            a.bind(loop);
            a.add(x86::ebx, x86::ptr(offsets, x86::esi, 2, 0, 4));
            a.inc(x86::esi);
            a.cmp(x86::esi, 16);
            a.jl(loop);
        }) });
        named.push_back({ &program.ScheduledLoop, generator.Kernel([&]
        {
            const auto loop = a.new_label();
            a.push(0);
            a.mov(x86::esi, 32);
            a.bind(loop);
            a.add(x86::ebx, x86::esi);
            a.dec(x86::esi);
            a.mov(x86::dword_ptr(x86::esp), x86::esi);
            a.jnz(loop);
            a.pop(x86::edi);
            a.add(x86::ebx, x86::edi);
        }) });
        // Scan existing bytes independently of the cost of building a
        // string on the stack. Include both a short name and a longer path.
        const auto imageScan = [&](guest::Address& address, unsigned length, bool copy)
        {
            const auto text = a.new_label();
            a.align(AlignMode::kData, 16);
            a.bind(text);
            for (unsigned i = 0; i < length; ++i)
                a.embed_uint8(0x61);
            a.embed_uint8(0);
            named.push_back({ &address, generator.Kernel([&]
            {
                const auto loop = a.new_label();
                a.lea(x86::esi, x86::ptr(text));
                a.mov(x86::eax, x86::esi);
                if (copy)
                {
                    a.mov(x86::edi, MicroData + HalfBytes - 512);
                    a.sub(x86::edi, x86::esi);
                }
                a.bind(loop);
                a.mov(x86::dl, x86::byte_ptr(x86::esi));
                if (copy)
                    a.mov(x86::byte_ptr(x86::edi, x86::esi), x86::dl);
                a.inc(x86::esi);
                a.test(x86::dl, x86::dl);
                a.jnz(loop);
                a.sub(x86::esi, x86::eax);
                a.add(x86::ebx, x86::esi);
            }) });
        };
        imageScan(program.ShortScan, 7, false);
        imageScan(program.LongScan, 127, false);
        imageScan(program.ShortCopy, 7, true);
        imageScan(program.LongCopy, 127, true);
        named.push_back({ &program.ByteScan, generator.Kernel([&]
        {
            const auto loop = a.new_label();
            a.push(0);
            for (int i = 0; i < 8; ++i)
                a.push(-1);
            a.mov(x86::esi, x86::esp);
            a.bind(loop);
            a.mov(x86::dl, x86::byte_ptr(x86::esi));
            a.inc(x86::esi);
            a.test(x86::dl, x86::dl);
            a.jnz(loop);
            a.sub(x86::esi, x86::esp);
            a.add(x86::ebx, x86::esi);
            a.add(x86::esp, 36);
        }) });
        const auto divide = [&](guest::Address& address, bool sign)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                a.mov(x86::eax, x86::ecx);
                if (sign)
                {
                    a.neg(x86::eax);
                    a.cdq();
                    a.idiv(x86::edi);
                }
                else
                {
                    a.xor_(x86::edx, x86::edx);
                    a.div(x86::edi);
                }
                a.add(x86::ebx, x86::eax);
                a.xor_(x86::ebx, x86::edx);
            }) });
        };
        divide(program.Divide, false);
        divide(program.SignedDivide, true);
        named.push_back({ &program.CopyArithmetic, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.imul(x86::edx, x86::edx, 112);
            a.mov(x86::esi, x86::edx);
            a.inc(x86::esi);
            a.mov(x86::edi, x86::ecx);
            a.neg(x86::edi);
            a.add(x86::ebx, x86::edx);
            a.xor_(x86::ebx, x86::esi);
            a.add(x86::ebx, x86::edi);
        }) });
        named.push_back({ &program.WideMultiply, generator.Kernel([&]
        {
            a.mov(x86::eax, x86::ecx);
            a.mul(x86::edi);
            a.add(x86::ebx, x86::eax);
            a.xor_(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.LiveCompare, generator.Kernel([&]
        {
            const auto equal = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 255);
            a.mov(x86::esi, 127);
            a.cmp(x86::edx, x86::esi);
            a.jz(equal);
            a.mov(x86::eax, x86::edx);
            a.cmova(x86::eax, x86::esi);
            a.add(x86::ebx, x86::eax);
            a.bind(equal);
        }) });
        named.push_back({ &program.Select, generator.Kernel([&]
        {
            a.push(63);
            a.mov(x86::esi, x86::ecx);
            a.and_(x86::esi, 127);
            a.cmp(x86::esi, x86::dword_ptr(x86::esp));
            a.cmovg(x86::esi, x86::dword_ptr(x86::esp));
            a.cmp(x86::esi, 63);
            a.setl(x86::dl);
            a.movzx(x86::edx, x86::dl);
            a.add(x86::ebx, x86::edx);
            a.add(x86::ebx, x86::esi);
            a.pop(x86::edi);
        }) });
        named.push_back({ &program.ByteSelect, generator.Kernel([&]
        {
            a.movzx(x86::esi, x86::cl);
            a.mov(x86::edx, 127);
            a.cmp(x86::cl, x86::dl);
            a.cmova(x86::esi, x86::edx);
            a.cmp(x86::cl, x86::dl);
            a.setb(x86::dl);
            a.movzx(x86::edx, x86::dl);
            a.add(x86::ebx, x86::edx);
            a.add(x86::ebx, x86::esi);
        }) });
        named.push_back({ &program.Mask, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 7);
            a.neg(x86::edx);
            a.sbb(x86::edx, x86::edx);
            a.and_(x86::edx, x86::ecx);
            a.add(x86::ebx, x86::edx);
        }) });
        const Label doubled = generator.Small(0);
        named.push_back({ &program.StackCleanup, generator.Kernel([&]
        {
            a.push(x86::ecx);
            a.push(x86::ebx);
            a.mov(x86::eax, x86::dword_ptr(x86::esp, 4));
            a.add(x86::esp, 8);
            a.call(doubled);
            a.add(x86::ebx, x86::eax);
        }) });
        const Label frameReturn = a.new_label();
        a.align(AlignMode::kCode, 16);
        a.bind(frameReturn);
        a.push(x86::ebp);
        a.mov(x86::ebp, x86::esp);
        a.mov(x86::eax, x86::dword_ptr(x86::ebp, 8));
        a.mov(x86::esp, x86::ebp);
        a.pop(x86::ebp);
        a.ret(4);
        named.push_back({ &program.FrameReturn, generator.Kernel([&]
        {
            a.push(x86::ecx);
            a.call(frameReturn);
            a.add(x86::ebx, x86::eax);
        }) });
        const Label pairReturn = a.new_label();
        a.align(AlignMode::kCode, 16);
        a.bind(pairReturn);
        a.push(x86::edi);
        a.push(x86::esi);
        a.lea(x86::eax, x86::ptr(x86::eax, 1));
        a.pop(x86::esi);
        a.pop(x86::edi);
        a.ret();
        named.push_back({ &program.PairReturn, generator.Caller(pairReturn) });
        named.push_back({ &program.CallDirect, generator.Kernel([&]
        {
            a.mov(x86::eax, x86::ebx);
            a.call(doubled);
            a.add(x86::ebx, x86::eax);
        }) });
        const Label addOne = generator.Small(1);
        named.push_back({ &program.CallSeries, generator.Kernel([&]
        {
            a.mov(x86::eax, x86::ebx);
            a.call(addOne);
            a.mov(x86::edx, x86::eax);
            a.call(addOne);
            a.lea(x86::eax, x86::ptr(x86::edx, x86::eax));
            a.call(addOne);
            a.add(x86::ebx, x86::eax);
        }) });
        const Label argument = a.new_label();
        a.align(AlignMode::kCode, 16);
        a.bind(argument);
        a.mov(x86::eax, x86::dword_ptr(x86::esp, 4));
        a.inc(x86::eax);
        a.ret();
        named.push_back({ &program.CallArguments, generator.Kernel([&]
        {
            a.push(x86::ecx);
            a.call(argument);
            a.add(x86::esp, 4);
            a.push(x86::eax);
            a.call(argument);
            a.add(x86::esp, 4);
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.CallGuard, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::eax, x86::ecx);
            a.and_(x86::eax, 7);
            a.call(doubled);
            a.test(x86::eax, x86::eax);
            a.jz(skip);
            a.call(addOne);
            a.bind(skip);
            a.add(x86::ebx, x86::eax);
        }) });
        std::vector<Label> smalls;
        for (std::int32_t index = 0; index < 16; index++)
        {
            smalls.push_back(generator.Small(index * 3 + 1));
        }
        const Label smallTable = generator.Table(smalls);
        named.push_back({ &program.CallIndirect, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 15);
            a.mov(x86::eax, x86::ebx);
            a.call(x86::ptr(smallTable, x86::edx, 2, 0, 4));
            a.add(x86::ebx, x86::eax);
        }) });
        const auto stringFill = [&](guest::Address& address, unsigned words)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                a.mov(x86::edx, x86::ecx);
                a.and_(x86::edx, 1023);
                a.shl(x86::edx, 8);
                a.push(x86::ecx);
                a.mov(x86::ecx, words);
                a.mov(x86::eax, x86::edx);
                a.lea(x86::edi, x86::ptr_abs(MicroData + (4u << 20), x86::edx));
                a.rep().stosd();
                a.pop(x86::ecx);
                a.add(x86::ebx, x86::dword_ptr(x86::edi, -4));
            }) });
        };
        stringFill(program.StringFill44, 11);
        stringFill(program.StringFill64, 16);
        stringFill(program.StringFill256, 64);
        const auto stringCopy = [&](guest::Address& address, unsigned words)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                a.mov(x86::edx, x86::ecx);
                a.and_(x86::edx, 1023);
                a.shl(x86::edx, 8);
                a.push(x86::ecx);
                a.push(x86::esi);
                a.lea(x86::esi, x86::ptr_abs(MicroData, x86::edx));
                a.lea(x86::edi, x86::ptr_abs(MicroData + (4u << 20), x86::edx));
                a.mov(x86::ecx, words);
                a.embed_uint8(0xF3);
                a.embed_uint8(0xA5);
                a.pop(x86::esi);
                a.pop(x86::ecx);
                a.add(x86::ebx, x86::edx);
            }) });
        };
        stringCopy(program.StringCopy, 64);
        stringCopy(program.StringCopy32, 8);
        stringCopy(program.StringCopy64, 16);
        stringCopy(program.StringCopy28, 7);
        stringCopy(program.StringCopy124, 31);
        stringCopy(program.StringCopy272, 68);
        named.push_back({ &program.FieldStores, generator.Kernel([&]
        {
            a.mov(x86::edx, MicroData + HalfBytes - 16);
            a.mov(x86::dword_ptr(x86::edx), x86::ebx);
            a.mov(x86::dword_ptr(x86::edx, 4), x86::ecx);
            a.mov(x86::dword_ptr(x86::edx, 8), x86::edi);
            a.add(x86::ebx, x86::dword_ptr(x86::edx, 4));
        }) });
        for (const bool aligned : { true, false })
        {
            named.push_back({ aligned ? &program.AlignedStore : &program.UnalignedStore, generator.Kernel([&]
            {
                a.mov(x86::edx, MicroData + HalfBytes - 16);
                a.movd(x86::xmm1, x86::ecx);
                if (aligned)
                {
                    a.movaps(x86::ptr(x86::edx), x86::xmm1);
                }
                else
                {
                    a.movups(x86::ptr(x86::edx), x86::xmm1);
                }
                a.inc(x86::ebx);
            }) });
        }
        const auto lanes = [&](guest::Address& address, bool mixed)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                a.sub(x86::esp, 16);
                a.movd(x86::xmm0, x86::ecx);
                a.movd(x86::xmm1, x86::ebx);
                if (mixed)
                    a.movups(x86::ptr(x86::esp), x86::xmm0);
                else
                {
                    a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                    a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm1);
                    a.movss(x86::dword_ptr(x86::esp, 8), x86::xmm0);
                }
                a.movss(x86::dword_ptr(x86::esp, 12), x86::xmm1);
                a.movups(x86::xmm0, x86::ptr(x86::esp));
                a.shufps(x86::xmm0, x86::xmm0, 0xff);
                a.movd(x86::edx, x86::xmm0);
                a.add(x86::ebx, x86::edx);
                a.add(x86::ebx, x86::ecx);
                a.add(x86::esp, 16);
            }) });
        };
        lanes(program.MixedLanes, true);
        lanes(program.StoredLanes, false);
        named.push_back({ &program.VectorRoot, generator.Kernel([&]
        {
            a.mov(x86::edi, x86::esp);
            a.and_(x86::esp, -16);
            a.sub(x86::esp, 16);
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.shufps(x86::xmm0, x86::xmm0, 0);
            a.mulss(x86::xmm0, x86::xmm0);
            a.movaps(x86::ptr(x86::esp), x86::xmm0);
            a.sqrtss(x86::xmm0, x86::xmm0);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.movaps(x86::xmm0, x86::ptr(x86::esp));
            a.cvttss2si(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
            a.mov(x86::esp, x86::edi);
        }) });
        named.push_back({ &program.StackReload, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::esp);
            a.and_(x86::esp, -16);
            a.sub(x86::esp, 32);
            a.movd(x86::xmm1, x86::ebx);
            a.movaps(x86::ptr(x86::esp, 16), x86::xmm1);
            a.mov(x86::edi, x86::eax);
            a.movaps(x86::xmm1, x86::ptr(x86::esp, 16));
            a.movd(x86::ebx, x86::xmm1);
            a.inc(x86::ebx);
            a.mov(x86::esp, x86::edx);
        }) });
        named.push_back({ &program.SSE, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.mulss(x86::xmm0, x86::xmm0);
            a.addss(x86::xmm0, x86::xmm0);
            a.cvttss2si(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
        }) });
        const auto signMask = [&](guest::Address& entry, bool bytes)
        {
            named.push_back({ &entry, generator.Kernel([&]
            {
                a.imul(x86::edx, x86::ecx, 0x41c64e6d);
                a.movd(x86::xmm0, x86::edx);
                a.shufps(x86::xmm0, x86::xmm0, 0);
                if (bytes)
                    a.pmovmskb(x86::eax, x86::xmm0);
                else
                    a.movmskps(x86::eax, x86::xmm0);
                a.add(x86::ebx, x86::eax);
            }) });
        };
        signMask(program.SignMask, false);
        signMask(program.ByteSignMask, true);
        named.push_back({ &program.LargePush, generator.Kernel([&]
        {
            a.push(0x12345678);
            a.push(0x3456789a);
            a.pop(x86::eax);
            a.pop(x86::edx);
            a.add(x86::ebx, x86::eax);
            a.xor_(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.LargeMove, generator.Kernel([&]
        {
            a.mov(x86::eax, 0x3456789a);
            a.mov(x86::edx, 0x12345678);
            a.add(x86::ebx, x86::eax);
            a.xor_(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ExtractField, generator.Kernel([&]
        {
            a.shr(x86::ebx, 16);
            a.and_(x86::ebx, 255);
            a.imul(x86::ebx, x86::ebx, 65537);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.PositionField, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::ebx, 15);
            a.shl(x86::ebx, 6);
            a.and_(x86::edx, 63);
            a.or_(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ShiftAdd, generator.Kernel([&]
        {
            a.shl(x86::ebx, 5);
            a.add(x86::ebx, x86::ecx);
            a.xor_(x86::ebx, 7);
        }) });
        named.push_back({ &program.SignedField, generator.Kernel([&]
        {
            a.shl(x86::ebx, 15);
            a.sar(x86::ebx, 15);
            a.sub(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ClearMask, generator.Kernel([&]
        {
            a.not_(x86::ebx);
            a.and_(x86::ebx, x86::ecx);
            a.add(x86::ebx, x86::edi);
        }) });
        named.push_back({ &program.NegateMask, generator.Kernel([&]
        {
            a.dec(x86::ebx);
            a.not_(x86::ebx);
            a.and_(x86::ebx, x86::ecx);
            a.add(x86::ebx, x86::edi);
        }) });
        named.push_back({ &program.ShiftLogic, generator.Kernel([&]
        {
            a.shr(x86::ebx, 3);
            a.xor_(x86::ebx, x86::ecx);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.FieldTest, generator.Kernel([&]
        {
            const auto skip = a.new_label();
            a.push(x86::ecx);
            a.mov(x86::al, x86::byte_ptr(x86::esp));
            a.test(x86::al, x86::al);
            a.pop(x86::edx);
            a.jz(skip);
            a.add(x86::ebx, x86::edx);
            a.bind(skip);
        }) });
        named.push_back({ &program.FloatFlags, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 3);
            a.imul(x86::edx, x86::edx, 0x7fc00000);
            a.movd(x86::xmm0, x86::edx);
            a.xorps(x86::xmm1, x86::xmm1);
            a.xor_(x86::eax, x86::eax);
            a.ucomiss(x86::xmm0, x86::xmm1);
            a.setb(x86::al);
            a.setz(x86::ah);
            a.setp(x86::dl);
            a.add(x86::ebx, x86::eax);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.FloatStatus, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 3);
            a.push(0x3f800000);
            a.push(x86::edx);
            a.fild(x86::dword_ptr(x86::esp));
            a.fcomp(x86::dword_ptr(x86::esp, 4));
            a.fnstsw(x86::ax);
            a.add(x86::esp, 8);
            a.and_(x86::eax, 0x4700);
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.PackedSelect, generator.Kernel([&]
        {
            a.sub(x86::esp, 8);
            a.mov(x86::dword_ptr(x86::esp), x86::ecx);
            a.mov(x86::dword_ptr(x86::esp, 4), x86::ebx);
            a.movd(x86::mm0, x86::dword_ptr(x86::esp, 4));
            a.movd(x86::mm1, x86::dword_ptr(x86::esp, 4));
            a.pcmpgtd(x86::mm0, x86::qword_ptr(x86::esp));
            a.pand(x86::mm1, x86::mm0);
            a.pandn(x86::mm0, x86::qword_ptr(x86::esp));
            a.por(x86::mm0, x86::mm1);
            a.movd(x86::ebx, x86::mm0);
            a.emms();
            a.add(x86::esp, 8);
            a.xor_(x86::ebx, 0x80000000u);
        }) });
        named.push_back({ &program.MoveDword, generator.Kernel([&]
        {
            a.sub(x86::esp, 8);
            a.mov(x86::dword_ptr(x86::esp, 4), x86::ebx);
            a.movd(x86::mm0, x86::dword_ptr(x86::esp, 4));
            a.movd(x86::dword_ptr(x86::esp), x86::mm0);
            a.emms();
            a.mov(x86::ebx, x86::dword_ptr(x86::esp));
            a.add(x86::esp, 8);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.MoveHalf, generator.Kernel([&]
        {
            a.sub(x86::esp, 8);
            a.movd(x86::xmm0, x86::ebx);
            a.movlhps(x86::xmm0, x86::xmm0);
            a.movhps(x86::qword_ptr(x86::esp), x86::xmm0);
            a.movlps(x86::xmm1, x86::qword_ptr(x86::esp));
            a.movd(x86::ebx, x86::xmm1);
            a.add(x86::esp, 8);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.Nibbles, generator.Kernel([&]
        {
            a.mov(x86::dl, x86::bl);
            a.shr(x86::bl, 4);
            a.shl(x86::dl, 4);
            a.or_(x86::bl, x86::dl);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ByteIndex, generator.Kernel([&]
        {
            a.shl(x86::bl, x86::cl);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.CarryChain, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.add(x86::ebx, 0x71234567);
            a.adc(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.BorrowSign, generator.Kernel([&]
        {
            a.cmp(x86::ebx, x86::ecx);
            a.sbb(x86::edx, x86::edx);
            a.sbb(x86::edx, -1);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ScalarBits, generator.Kernel([&]
        {
            a.movd(x86::xmm0, x86::ebx);
            a.sub(x86::esp, 4);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.mov(x86::ebx, x86::dword_ptr(x86::esp));
            a.add(x86::esp, 4);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ScalarSum, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ebx);
            a.and_(x86::edx, 1023);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.sub(x86::esp, 4);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.addss(x86::xmm0, x86::dword_ptr(x86::esp));
            a.add(x86::esp, 4);
            a.cvttss2si(x86::ebx, x86::xmm0);
            a.add(x86::ebx, x86::ecx);
        }) });
        named.push_back({ &program.ScalarSpill, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.xor_(x86::edx, x86::ebx);
            a.and_(x86::edx, 0x007fffff);
            a.or_(x86::edx, 0x3f800000);
            a.sub(x86::esp, 8);
            a.mov(x86::dword_ptr(x86::esp, 4), x86::edx);
            a.movss(x86::xmm0, x86::dword_ptr(x86::esp, 4));
            a.addss(x86::xmm0, x86::xmm0);
            a.movd(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
            a.add(x86::esp, 8);
        }) });
        named.push_back({ &program.ScalarStores, generator.Kernel([&]
        {
            a.movd(x86::xmm0, x86::ecx);
            a.movd(x86::xmm1, x86::edi);
            a.sub(x86::esp, 16);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm0);
            a.movss(x86::dword_ptr(x86::esp, 12), x86::xmm1);
            a.movss(x86::dword_ptr(x86::esp, 8), x86::xmm0);
            a.mov(x86::edx, x86::dword_ptr(x86::esp, 4));
            a.xor_(x86::edx, x86::dword_ptr(x86::esp, 12));
            a.add(x86::ebx, x86::edx);
            a.add(x86::esp, 16);
        }) });
        named.push_back({ &program.Clamp, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 255);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.mov(x86::edx, 192);
            a.cvtsi2ss(x86::xmm1, x86::edx);
            a.mov(x86::edx, 64);
            a.cvtsi2ss(x86::xmm2, x86::edx);
            a.sub(x86::esp, 12);
            a.movss(x86::dword_ptr(x86::esp, 8), x86::xmm1);
            a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm2);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.movss(x86::xmm0, x86::dword_ptr(x86::esp));
            a.maxss(x86::xmm0, x86::dword_ptr(x86::esp, 4));
            a.minss(x86::xmm0, x86::dword_ptr(x86::esp, 8));
            a.add(x86::esp, 12);
            a.cvttss2si(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.ScalarChain, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.xorps(x86::xmm0, x86::xmm0);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.movaps(x86::xmm1, x86::xmm0);
            a.addss(x86::xmm1, x86::xmm0);
            a.mulss(x86::xmm1, x86::xmm0);
            a.subss(x86::xmm1, x86::xmm0);
            a.cvttss2si(x86::edx, x86::xmm1);
            a.add(x86::ebx, x86::edx);
        }) });
        const auto broadcast = [&](guest::Address& address, bool stack)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                if (stack)
                {
                    a.mov(x86::edx, x86::ebx);
                    a.and_(x86::edx, 1023);
                    a.inc(x86::edx);
                    a.movd(x86::xmm0, x86::edx);
                    a.push(x86::eax);
                    a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
                    a.lea(x86::edx, x86::ptr(x86::esp));
                }
                else
                {
                    // Broadcast the original count from the argument slot.
                    a.lea(x86::edx, x86::ptr(x86::esp, 20));
                }
                a.movss(x86::xmm1, x86::dword_ptr(x86::edx));
                a.shufps(x86::xmm1, x86::xmm1, 0);
                a.movhlps(x86::xmm1, x86::xmm1);
                a.movd(x86::eax, x86::xmm1);
                a.add(x86::ebx, x86::eax);
                if (stack)
                    a.pop(x86::edx);
            }) });
        };
        broadcast(program.StackBroadcast, true);
        broadcast(program.LoadBroadcast, false);
        named.push_back({ &program.ShufflePair, generator.Kernel([&]
        {
            a.push(x86::edx);
            a.movd(x86::xmm0, x86::ecx);
            a.shufps(x86::xmm0, x86::xmm0, 0);
            a.movd(x86::xmm1, x86::edi);
            a.shufps(x86::xmm1, x86::xmm1, 0);
            a.unpckhps(x86::xmm1, x86::xmm0);
            a.shufps(x86::xmm0, x86::xmm1, 0x94);
            a.movaps(x86::xmm2, x86::xmm0);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.shufps(x86::xmm2, x86::xmm0, 0x39);
            a.xorps(x86::xmm2, x86::xmm0);
            a.movhlps(x86::xmm2, x86::xmm2);
            a.movd(x86::eax, x86::xmm2);
            a.add(x86::ebx, x86::eax);
            a.pop(x86::edx);
        }) });
        named.push_back({ &program.LengthSquared, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.inc(x86::edx);
            a.cvtsi2ss(x86::xmm1, x86::edx);
            a.unpcklps(x86::xmm0, x86::xmm1);
            a.movlhps(x86::xmm0, x86::xmm1);
            a.mulps(x86::xmm0, x86::xmm0);
            a.movaps(x86::xmm1, x86::xmm0);
            a.shufps(x86::xmm1, x86::xmm0, 0x39);
            a.movaps(x86::xmm2, x86::xmm1);
            a.addss(x86::xmm0, x86::xmm1);
            a.shufps(x86::xmm2, x86::xmm1, 0x39);
            a.addss(x86::xmm0, x86::xmm2);
            a.cvttss2si(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
        }) });
        const auto bounds = [&](guest::Address& address, bool scheduled)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                const Label outside = a.new_label();
                a.mov(x86::edx, 32);
                a.cvtsi2ss(x86::xmm1, x86::edx);
                a.mov(x86::edx, 991);
                a.cvtsi2ss(x86::xmm2, x86::edx);
                a.mov(x86::edx, x86::ecx);
                a.and_(x86::edx, 1023);
                for (const int mask : { 0, 341, 1023 })
                {
                    if (mask)
                        a.xor_(x86::edx, mask);
                    a.cvtsi2ss(x86::xmm0, x86::edx);
                    a.comiss(x86::xmm0, x86::xmm1);
                    if (scheduled)
                        a.movaps(x86::xmm3, x86::xmm2);
                    a.jb(outside);
                    a.comiss(scheduled ? x86::xmm3 : x86::xmm2, x86::xmm0);
                    if (scheduled)
                        a.mov(x86::esi, x86::ecx);
                    a.jb(outside);
                }
                a.add(x86::ebx, x86::ecx);
                a.bind(outside);
            }) });
        };
        const auto statusBranch = [&](guest::Address& address, bool parity)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                const auto skip = a.new_label();
                a.mov(x86::edx, x86::ecx);
                a.and_(x86::edx, 7);
                a.push(x86::edx);
                a.fild(x86::dword_ptr(x86::esp));
                a.pop(x86::edx);
                if (parity)
                {
                    a.fldz();
                    a.fucompp();
                    a.fnstsw(x86::ax);
                    a.test(x86::ah, 0x05);
                    a.jnp(skip);
                }
                else
                {
                    a.push(0);
                    a.fcomp(x86::dword_ptr(x86::esp));
                    a.fnstsw(x86::ax);
                    a.test(x86::ah, 0x41);
                    a.jz(skip);
                }
                a.add(x86::ebx, x86::ecx);
                a.bind(skip);
                if (!parity)
                    a.pop(x86::edx);
            }) });
        };
        statusBranch(program.StatusZero, false);
        statusBranch(program.StatusParity, true);
        const auto popBranch = [&](guest::Address& address, bool parity)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                const auto skip = a.new_label();
                a.mov(x86::edx, x86::ecx);
                a.and_(x86::edx, 7);
                a.push(x86::edx);
                a.fldz();
                a.fild(x86::dword_ptr(x86::esp));
                a.pop(x86::edx);
                a.fucomip(x86::st1);
                a.fstp(x86::st0);
                if (parity)
                {
                    a.lahf();
                    a.test(x86::ah, 0x44);
                    a.jp(skip);
                }
                else
                    a.ja(skip);
                a.add(x86::ebx, x86::ecx);
                a.bind(skip);
            }) });
        };
        popBranch(program.PopParity, true);
        popBranch(program.PopBranch, false);
        named.push_back({ &program.FloatParity, generator.Kernel([&]
        {
            const auto skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 7);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.xorps(x86::xmm1, x86::xmm1);
            a.ucomiss(x86::xmm0, x86::xmm1);
            a.lahf();
            a.test(x86::ah, 0x44);
            a.jp(skip);
            a.add(x86::ebx, x86::ecx);
            a.bind(skip);
        }) });
        bounds(program.Bounds, false);
        bounds(program.ScheduledBounds, true);
        const Label floatCall = a.new_label();
        a.align(AlignMode::kCode, 16);
        a.bind(floatCall);
        a.addss(x86::xmm0, x86::xmm0);
        a.movss(x86::dword_ptr(x86::esp, 4), x86::xmm0);
        a.fld(x86::dword_ptr(x86::esp, 4));
        a.ret();
        named.push_back({ &program.FloatCall, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ebx);
            a.and_(x86::edx, 1023);
            a.inc(x86::edx);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.push(x86::edx);
            a.call(floatCall);
            a.fstp(x86::dword_ptr(x86::esp));
            a.movss(x86::xmm1, x86::dword_ptr(x86::esp));
            a.pop(x86::edx);
            a.cvttss2si(x86::edx, x86::xmm1);
            a.add(x86::ebx, x86::edx);
        }) });
        const auto scalarReturn = [&](guest::Address& address, bool pointer)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                a.mov(x86::edx, x86::ebx);
                a.and_(x86::edx, 1023);
                a.inc(x86::edx);
                a.cvtsi2ss(x86::xmm0, x86::edx);
                a.push(x86::edx);
                if (pointer)
                    a.lea(x86::edx, x86::ptr(x86::esp));
                a.addss(x86::xmm0, x86::xmm0);
                a.movss(x86::dword_ptr(pointer ? x86::edx : x86::esp), x86::xmm0);
                a.fld(x86::dword_ptr(x86::esp));
                a.fstp(x86::dword_ptr(x86::esp));
                a.movss(x86::xmm1, x86::dword_ptr(x86::esp));
                a.pop(x86::edx);
                a.cvttss2si(x86::edx, x86::xmm1);
                a.add(x86::ebx, x86::edx);
            }) });
        };
        scalarReturn(program.ScalarReturn, true);
        named.push_back({ &program.AbsoluteBound, generator.Kernel([&]
        {
            const Label skip = a.new_label();
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.sub(x86::edx, 512);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.push(0x43800000);
            a.push(x86::edx);
            a.movss(x86::dword_ptr(x86::esp), x86::xmm0);
            a.fld(x86::dword_ptr(x86::esp));
            a.fabs();
            a.fstp(x86::dword_ptr(x86::esp));
            a.movss(x86::xmm0, x86::dword_ptr(x86::esp, 4));
            a.comiss(x86::xmm0, x86::dword_ptr(x86::esp));
            a.jb(skip);
            a.add(x86::ebx, x86::ecx);
            a.bind(skip);
            a.add(x86::esp, 8);
        }) });
        scalarReturn(program.StackReturn, false);
        {
            const auto entry = a.new_label();
            const auto loop = a.new_label();
            named.push_back({ &program.Precision, entry });
            a.align(AlignMode::kCode, 16);
            a.bind(entry);
            generator.Enter();
            a.push(0);
            a.fnstcw(x86::word_ptr(x86::esp));
            a.push(0x007f);
            a.fldcw(x86::word_ptr(x86::esp));
            a.push(0x3b808081);
            a.bind(loop);
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.push(x86::edx);
            a.fild(x86::dword_ptr(x86::esp));
            a.fmul(x86::dword_ptr(x86::esp, 4));
            a.fmul(x86::st0, x86::st0);
            a.fstp(x86::dword_ptr(x86::esp));
            a.pop(x86::edx);
            a.add(x86::ebx, x86::edx);
            a.dec(x86::ecx);
            a.jnz(loop);
            a.fldcw(x86::word_ptr(x86::esp, 8));
            a.add(x86::esp, 12);
            generator.Leave();
        }
        const auto integerSpill = [&](guest::Address& address, bool chain)
        {
            named.push_back({ &address, generator.Kernel([&]
            {
                a.mov(x86::edx, x86::ecx);
                if (chain)
                    a.xor_(x86::edx, x86::ebx);
                a.and_(x86::edx, 65535);
                a.sub(x86::edx, 32768);
                a.sub(x86::esp, 8);
                a.mov(x86::dword_ptr(x86::esp, 4), x86::edx);
                a.fild(x86::dword_ptr(x86::esp, 4));
                a.fstp(x86::dword_ptr(x86::esp));
                a.add(x86::ebx, x86::dword_ptr(x86::esp));
                a.add(x86::esp, 8);
            }) });
        };
        integerSpill(program.IntegerSpill, false);
        integerSpill(program.IntegerChain, true);
        named.push_back({ &program.X87, generator.Kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.push(x86::edx);
            // fild dword [esp]; fld st0; fmulp st1; fistp dword [esp]
            for (const std::uint8_t byte : { 0xDB, 0x04, 0x24, 0xD9, 0xC0, 0xDE, 0xC9, 0xDB, 0x1C, 0x24 })
            {
                a.embed_uint8(byte);
            }
            a.pop(x86::edx);
            a.add(x86::ebx, x86::edx);
        }) });

        const Label plain = generator.Small(1);
        const Label bound = generator.Small(1);
        const Label leanBound = generator.Small(1);
        const Label hooked = generator.Small(1);
        const Label returned = generator.Small(1);
        named.push_back({ &program.CallPlain, generator.Caller(plain) });
        named.push_back({ &program.CallBound, generator.Caller(bound) });
        named.push_back({ &program.BoundTarget, bound });
        named.push_back({ &program.CallBoundLean, generator.Caller(leanBound) });
        named.push_back({ &program.LeanBoundTarget, leanBound });
        const Label nested = generator.Small(1);
        const Label nestedStack = generator.Small(1);
        named.push_back({ &program.Increment, plain });
        named.push_back({ &program.CallNested, generator.Caller(nested) });
        named.push_back({ &program.NestedTarget, nested });
        named.push_back({ &program.CallNestedStack, generator.Caller(nestedStack) });
        named.push_back({ &program.NestedStackTarget, nestedStack });
        named.push_back({ &program.CallHooked, generator.Caller(hooked) });
        named.push_back({ &program.HookedTarget, hooked });
        named.push_back({ &program.CallReturned, generator.Caller(returned) });
        named.push_back({ &program.ReturnedTarget, returned });
        const Label hookedInstruction = a.new_label();
        named.push_back({ &program.InstructionLoop, generator.Kernel([&]
        {
            a.bind(hookedInstruction);
            a.add(x86::ebx, 3);
        }) });
        named.push_back({ &program.HookedInstruction, hookedInstruction });

        // Three tiers, so that a root's calls stay few: roots call middles and leaves,
        // middles call leaves, leaves call none.
        const std::uint32_t roots = std::max(functions / 4, 1u);
        const std::uint32_t middles = std::max(functions / 4, 1u);
        const std::uint32_t leaves = std::max(functions - roots - middles, 1u);
        std::vector<Label> rootLabels, middleLabels, leafLabels;
        for (std::uint32_t index = 0; index < roots; index++)
        {
            rootLabels.push_back(a.new_label());
        }
        for (std::uint32_t index = 0; index < middles; index++)
        {
            middleLabels.push_back(a.new_label());
        }
        for (std::uint32_t index = 0; index < leaves; index++)
        {
            leafLabels.push_back(a.new_label());
        }
        const auto sample = [&generator](const std::vector<Label>& from)
        {
            std::vector<Label> picked;
            for (std::uint32_t index = 0; index < TableEntries; index++)
            {
                picked.push_back(from[generator.Pick(0, static_cast<std::uint32_t>(from.size()) - 1)]);
            }
            return picked;
        };
        const Label middleTable = generator.Table(sample(middleLabels));
        const Label leafTable = generator.Table(sample(leafLabels));
        std::vector<Label> rootCallees = middleLabels;
        rootCallees.insert(rootCallees.end(), leafLabels.begin(), leafLabels.end());
        for (const Label& label : rootLabels)
        {
            generator.Function(label, rootCallees, middleTable);
        }
        for (const Label& label : middleLabels)
        {
            generator.Function(label, leafLabels, leafTable);
        }
        for (const Label& label : leafLabels)
        {
            generator.Function(label, {}, leafTable);
        }

        const Label driver = a.new_label();
        const Label pass = a.new_label();
        a.align(AlignMode::kCode, 16);
        a.bind(driver);
        a.push(x86::ebx);
        a.push(x86::esi);
        a.push(x86::edi);
        a.push(x86::ebp);
        a.mov(x86::ebp, x86::dword_ptr(x86::esp, 20));
        a.cld();
        a.mov(x86::eax, 0x1234);
        a.bind(pass);
        for (const Label& label : rootLabels)
        {
            a.call(label);
        }
        a.dec(x86::ebp);
        a.jnz(pass);
        a.pop(x86::ebp);
        a.pop(x86::edi);
        a.pop(x86::esi);
        a.pop(x86::ebx);
        a.ret();
        named.push_back({ &program.Driver, driver });

        generator.EmitTables();
        Check(code.flatten());
        Check(code.resolve_cross_section_fixups());
        Check(code.relocate_to_base(BenchmarkImage::TextAddress));
        const std::size_t size = code.code_size();
        if (size > BenchmarkImage::MostCode)
        {
            throw std::runtime_error("the generated code does not fit below .data");
        }
        program.Code.resize(size);
        Check(code.copy_flattened_data(program.Code.data(), size, CopySectionFlags::kPadTargetBuffer));
        for (const auto& [address, label] : named)
        {
            *address = static_cast<guest::Address>(BenchmarkImage::TextAddress + code.label_offset_from_base(label));
        }
        program.Functions = roots + middles + leaves;
        program.Roots = roots;
        return program;
    }
}
