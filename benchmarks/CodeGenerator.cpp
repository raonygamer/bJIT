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

        // The micro kernels' half of the working area, and the macro program's.
        constexpr guest::Address MicroData = BenchmarkImage::DataAddress;
        constexpr std::uint32_t HalfBytes = BenchmarkImage::DataSize / 2;
        constexpr std::uint32_t HalfDwords = HalfBytes / 4;
        constexpr guest::Address MacroData = MicroData + HalfBytes;
        constexpr std::uint32_t MacroMask = HalfDwords - 1;
        constexpr std::uint32_t TableEntries = 256;

        x86::Mem dword(guest::Address base, const x86::Gp& index)
        {
            return x86::ptr_abs(base, index, 2, 4);
        }

        void check(asmjit::Error error)
        {
            if (error != asmjit::Error::kOk)
            {
                throw std::runtime_error("asmjit failed: " + std::to_string(static_cast<std::uint32_t>(error)));
            }
        }

        class Generator
        {
        public:
            Generator(x86::Assembler& assembler, std::uint32_t seed) :
                m_A(assembler),
                m_Random(seed)
            {
            }

            // Saves the registers callees keep, and loads the count into ECX.
            void enter()
            {
                m_A.push(x86::ebx);
                m_A.push(x86::esi);
                m_A.push(x86::edi);
                m_A.push(x86::ebp);
                m_A.mov(x86::ecx, x86::dword_ptr(x86::esp, 20));
                m_A.xor_(x86::ebx, x86::ebx);
                m_A.cld();
            }

            // Returns EBX.
            void leave()
            {
                m_A.mov(x86::eax, x86::ebx);
                m_A.pop(x86::ebp);
                m_A.pop(x86::edi);
                m_A.pop(x86::esi);
                m_A.pop(x86::ebx);
                m_A.ret();
            }

            template <typename Body>
            Label kernel(Body body)
            {
                const Label entry = m_A.new_label();
                const Label loop = m_A.new_label();
                m_A.align(AlignMode::kCode, 16);
                m_A.bind(entry);
                enter();
                m_A.mov(x86::eax, 1);
                m_A.mov(x86::edi, 12345);
                m_A.xor_(x86::esi, x86::esi);
                m_A.align(AlignMode::kCode, 16);
                m_A.bind(loop);
                body();
                m_A.dec(x86::ecx);
                m_A.jnz(loop);
                leave();
                return entry;
            }

            // lea eax, [eax + add]; ret
            Label small(std::int32_t add)
            {
                const Label entry = m_A.new_label();
                m_A.align(AlignMode::kCode, 16);
                m_A.bind(entry);
                m_A.lea(x86::eax, x86::ptr(x86::eax, add));
                m_A.ret();
                return entry;
            }

            // A loop of calls to target, each with EBX in EAX, adding the result to EBX.
            Label caller(Label target)
            {
                return kernel([&]
                {
                    m_A.mov(x86::eax, x86::ebx);
                    m_A.call(target);
                    m_A.add(x86::ebx, x86::eax);
                });
            }

            Label table(std::vector<Label> entries)
            {
                const Label label = m_A.new_label();
                m_Tables.push_back({ label, std::move(entries) });
                return label;
            }

            void emitTables()
            {
                for (const PendingTable& table : m_Tables)
                {
                    m_A.align(AlignMode::kData, 4);
                    m_A.bind(table.Target);
                    for (const Label& entry : table.Entries)
                    {
                        m_A.embed_label(entry, 4);
                    }
                }
                m_Tables.clear();
            }

            // A random function of the macro program, which may call callees directly and
            // through calleeTable. Takes and returns EAX; keeps EBX, ESI, EDI and EBP.
            void function(Label entry, const std::vector<Label>& callees, Label calleeTable)
            {
                m_A.align(AlignMode::kCode, 16);
                m_A.bind(entry);
                m_A.push(x86::ebx);
                m_A.push(x86::esi);
                m_A.push(x86::edi);
                m_A.push(x86::ebp);
                m_A.mov(x86::ebx, x86::eax);
                m_A.lea(x86::esi, x86::ptr(x86::eax, static_cast<std::int32_t>(next())));
                m_A.mov(x86::edi, x86::eax);
                m_A.xor_(x86::edx, x86::edx);
                const std::uint32_t blocks = pick(3, 10);
                std::uint32_t calls = 0;
                for (std::uint32_t block = 0; block < blocks; block++)
                {
                    const std::uint32_t kind = pick(0, 13);
                    if ((kind == 12 || kind == 13) && !callees.empty() && calls < 2)
                    {
                        calls++;
                        if (kind == 12)
                        {
                            m_A.call(callees[pick(0, static_cast<std::uint32_t>(callees.size()) - 1)]);
                        }
                        else
                        {
                            m_A.mov(x86::edx, x86::eax);
                            m_A.and_(x86::edx, TableEntries - 1);
                            m_A.call(x86::ptr(calleeTable, x86::edx, 2, 0, 4));
                        }
                        m_A.add(x86::ebx, x86::eax);
                        continue;
                    }
                    switch (kind % 12)
                    {
                    case 0:
                    case 1:
                        alu(pick(4, 16));
                        break;
                    case 2:
                        flags();
                        break;
                    case 3:
                    case 4:
                        memoryLoop(pick(0, 3));
                        break;
                    case 5:
                        branches();
                        break;
                    case 6:
                        jumpTable();
                        break;
                    case 7:
                        frame();
                        break;
                    case 8:
                        string();
                        break;
                    case 9:
                        sse();
                        break;
                    case 10:
                        x87();
                        break;
                    default:
                        divideAndBytes();
                        break;
                    }
                }
                m_A.add(x86::eax, x86::ebx);
                m_A.xor_(x86::eax, x86::esi);
                m_A.add(x86::eax, x86::edi);
                m_A.pop(x86::ebp);
                m_A.pop(x86::edi);
                m_A.pop(x86::esi);
                m_A.pop(x86::ebx);
                m_A.ret();
            }

            std::uint32_t pick(std::uint32_t least, std::uint32_t most)
            {
                return std::uniform_int_distribution<std::uint32_t>(least, most)(m_Random);
            }

            std::uint32_t next()
            {
                return m_Random();
            }

        private:
            struct PendingTable
            {
                Label Target;
                std::vector<Label> Entries;
            };

            const x86::Gp& work()
            {
                static const std::array<x86::Gp, 5> registers = { x86::eax, x86::ebx, x86::esi, x86::edi, x86::edx };
                return registers[pick(0, static_cast<std::uint32_t>(registers.size()) - 1)];
            }

            x86::CondCode condition()
            {
                static constexpr std::array<x86::CondCode, 8> conditions = { x86::CondCode::kZero, x86::CondCode::kNotZero, x86::CondCode::kC, x86::CondCode::kNC, x86::CondCode::kS, x86::CondCode::kL, x86::CondCode::kG, x86::CondCode::kBE };
                return conditions[pick(0, static_cast<std::uint32_t>(conditions.size()) - 1)];
            }

            void alu(std::uint32_t count)
            {
                for (std::uint32_t operation = 0; operation < count; operation++)
                {
                    const x86::Gp& left = work();
                    const x86::Gp& right = work();
                    switch (pick(0, 13))
                    {
                    case 0:
                        m_A.add(left, right);
                        break;
                    case 1:
                        m_A.sub(left, right);
                        break;
                    case 2:
                        m_A.xor_(left, right);
                        break;
                    case 3:
                        m_A.and_(left, static_cast<std::int32_t>(next() | 0x0F0F0F0F));
                        break;
                    case 4:
                        m_A.or_(left, right);
                        break;
                    case 5:
                        m_A.imul(left, right, static_cast<std::int32_t>(next() | 1));
                        break;
                    case 6:
                        m_A.shl(left, pick(1, 7));
                        break;
                    case 7:
                        m_A.shr(left, pick(1, 7));
                        break;
                    case 8:
                        m_A.ror(left, pick(1, 31));
                        break;
                    case 9:
                        m_A.lea(left, x86::ptr(left, right, pick(0, 3), static_cast<std::int32_t>(next() & 0xFFFF)));
                        break;
                    case 10:
                        m_A.neg(left);
                        break;
                    case 11:
                        m_A.not_(left);
                        break;
                    case 12:
                        m_A.inc(left);
                        break;
                    default:
                        m_A.add(left, static_cast<std::int32_t>(next()));
                        break;
                    }
                }
            }

            void flags()
            {
                m_A.cmp(work(), work());
                m_A.set(condition(), x86::dl);
                m_A.movzx(x86::edx, x86::dl);
                m_A.add(x86::eax, x86::edx);
                m_A.cmp(x86::esi, x86::edi);
                m_A.adc(x86::eax, static_cast<std::int32_t>(next() & 0xFF));
                m_A.sbb(x86::ebx, x86::edx);
                m_A.cmp(work(), work());
                m_A.cmov(condition(), x86::eax, x86::esi);
            }

            // A loop over the working area: sequential, strided by a cache line or by a
            // page and more, or at random places.
            void memoryLoop(std::uint32_t pattern)
            {
                const Label loop = m_A.new_label();
                m_A.mov(x86::ecx, pick(4, 48));
                m_A.mov(x86::edi, x86::eax);
                m_A.and_(x86::edi, MacroMask);
                m_A.bind(loop);
                const x86::Gp& index = pattern == 3 ? x86::esi : x86::edi;
                if (pattern == 3)
                {
                    m_A.imul(x86::edi, x86::edi, 1664525);
                    m_A.add(x86::edi, 1013904223);
                    m_A.mov(x86::esi, x86::edi);
                    m_A.shr(x86::esi, 9);
                    m_A.and_(x86::esi, MacroMask);
                }
                m_A.mov(x86::edx, dword(MacroData, index));
                m_A.add(x86::eax, x86::edx);
                m_A.xor_(dword(MacroData, index), x86::eax);
                if (pattern != 3)
                {
                    static constexpr std::array<std::int32_t, 3> steps = { 1, 16, 1031 };
                    m_A.add(x86::edi, steps[pattern]);
                    m_A.and_(x86::edi, MacroMask);
                }
                m_A.rol(x86::eax, 3);
                m_A.dec(x86::ecx);
                m_A.jnz(loop);
            }

            void branches()
            {
                const Label otherwise = m_A.new_label();
                const Label end = m_A.new_label();
                m_A.test(work(), 1u << pick(0, 31));
                m_A.j(condition(), otherwise);
                alu(pick(2, 5));
                m_A.jmp(end);
                m_A.bind(otherwise);
                alu(pick(2, 5));
                m_A.bind(end);
            }

            void jumpTable()
            {
                std::vector<Label> cases;
                const Label end = m_A.new_label();
                for (std::uint32_t index = 0; index < 8; index++)
                {
                    cases.push_back(m_A.new_label());
                }
                const Label caseTable = table(cases);
                m_A.mov(x86::edx, work());
                m_A.shr(x86::edx, pick(0, 20));
                m_A.and_(x86::edx, 7);
                m_A.jmp(x86::ptr(caseTable, x86::edx, 2, 0, 4));
                for (const Label& label : cases)
                {
                    m_A.bind(label);
                    alu(pick(1, 3));
                    m_A.jmp(end);
                }
                m_A.bind(end);
            }

            void frame()
            {
                m_A.push(x86::ebp);
                m_A.mov(x86::ebp, x86::esp);
                m_A.sub(x86::esp, 32);
                m_A.mov(x86::dword_ptr(x86::ebp, -4), x86::eax);
                m_A.mov(x86::dword_ptr(x86::ebp, -8), x86::ebx);
                m_A.mov(x86::dword_ptr(x86::ebp, -12), x86::esi);
                alu(pick(1, 4));
                m_A.add(x86::eax, x86::dword_ptr(x86::ebp, -8));
                m_A.xor_(x86::ebx, x86::dword_ptr(x86::ebp, -4));
                m_A.sub(x86::esi, x86::dword_ptr(x86::ebp, -12));
                m_A.mov(x86::esp, x86::ebp);
                m_A.pop(x86::ebp);
            }

            // rep movsd or rep stosd of a few dwords, from the first half of the macro
            // program's area to its second.
            void string()
            {
                m_A.mov(x86::edx, x86::eax);
                m_A.and_(x86::edx, HalfDwords / 2 - 64);
                m_A.lea(x86::esi, dword(MacroData, x86::edx));
                m_A.lea(x86::edi, x86::ptr(x86::esi, static_cast<std::int32_t>(HalfBytes / 2)));
                m_A.push(x86::ecx);
                m_A.mov(x86::ecx, pick(4, 48));
                m_A.embed_uint8(0xF3);
                m_A.embed_uint8(pick(0, 1) == 0 ? 0xA5 : 0xAB);
                m_A.pop(x86::ecx);
            }

            void sse()
            {
                m_A.cvtsi2ss(x86::xmm0, x86::eax);
                m_A.cvtsi2ss(x86::xmm1, x86::ebx);
                m_A.mulss(x86::xmm0, x86::xmm1);
                m_A.addss(x86::xmm0, x86::xmm1);
                m_A.sqrtss(x86::xmm0, x86::xmm0);
                m_A.cvttss2si(x86::edx, x86::xmm0);
                m_A.xor_(x86::eax, x86::edx);
            }

            void x87()
            {
                m_A.push(x86::eax);
                // fild dword [esp]; fld st0; fmulp st1; fsqrt; fistp dword [esp]
                for (const std::uint8_t byte : { 0xDB, 0x04, 0x24, 0xD9, 0xC0, 0xDE, 0xC9, 0xD9, 0xFA, 0xDB, 0x1C, 0x24 })
                {
                    m_A.embed_uint8(byte);
                }
                m_A.pop(x86::edx);
                m_A.add(x86::esi, x86::edx);
            }

            void divideAndBytes()
            {
                m_A.mov(x86::ecx, x86::ebx);
                m_A.or_(x86::ecx, 1);
                m_A.xor_(x86::edx, x86::edx);
                m_A.div(x86::edx, x86::eax, x86::ecx);
                m_A.add(x86::esi, x86::edx);
                m_A.movzx(x86::edx, x86::al);
                m_A.add(x86::bl, x86::dl);
                m_A.mov(x86::dx, x86::si);
                m_A.add(x86::di, x86::dx);
                m_A.movsx(x86::edx, x86::bh);
                m_A.xor_(x86::eax, x86::edx);
            }

            x86::Assembler& m_A;
            std::mt19937 m_Random;
            std::vector<PendingTable> m_Tables;
        };
    }

    Program generate(std::uint32_t functions, std::uint32_t seed)
    {
        CodeHolder code;
        check(code.init(Environment(Arch::kX86), BenchmarkImage::TextAddress));
        x86::Assembler a(&code);
        Generator generator(a, seed);
        Program program;
        std::vector<std::pair<guest::Address*, Label>> named;

        named.push_back({ &program.ALU, generator.kernel([&]
        {
            a.imul(x86::eax, x86::eax, 1664525);
            a.add(x86::eax, 1013904223);
            a.mov(x86::edx, x86::eax);
            a.shr(x86::edx, 13);
            a.xor_(x86::eax, x86::edx);
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.MemorySequential, generator.kernel([&]
        {
            a.add(x86::ebx, dword(MicroData, x86::esi));
            a.add(x86::ebx, x86::esi);
            a.inc(x86::esi);
            a.and_(x86::esi, (1u << 20) - 1);
        }) });
        named.push_back({ &program.MemoryRandom, generator.kernel([&]
        {
            a.imul(x86::edi, x86::edi, 1664525);
            a.add(x86::edi, 1013904223);
            a.mov(x86::edx, x86::edi);
            a.shr(x86::edx, 10);
            a.and_(x86::edx, HalfDwords - 1);
            a.add(x86::ebx, dword(MicroData, x86::edx));
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.Branches, generator.kernel([&]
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
        const Label doubled = generator.small(0);
        named.push_back({ &program.CallDirect, generator.kernel([&]
        {
            a.mov(x86::eax, x86::ebx);
            a.call(doubled);
            a.add(x86::ebx, x86::eax);
        }) });
        std::vector<Label> smalls;
        for (std::int32_t index = 0; index < 16; index++)
        {
            smalls.push_back(generator.small(index * 3 + 1));
        }
        const Label smallTable = generator.table(smalls);
        named.push_back({ &program.CallIndirect, generator.kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 15);
            a.mov(x86::eax, x86::ebx);
            a.call(x86::ptr(smallTable, x86::edx, 2, 0, 4));
            a.add(x86::ebx, x86::eax);
        }) });
        named.push_back({ &program.StringCopy, generator.kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.shl(x86::edx, 8);
            a.push(x86::ecx);
            a.push(x86::esi);
            a.lea(x86::esi, x86::ptr_abs(MicroData, x86::edx));
            a.lea(x86::edi, x86::ptr_abs(MicroData + (4u << 20), x86::edx));
            a.mov(x86::ecx, 64);
            a.embed_uint8(0xF3);
            a.embed_uint8(0xA5);
            a.pop(x86::esi);
            a.pop(x86::ecx);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.SSE, generator.kernel([&]
        {
            a.mov(x86::edx, x86::ecx);
            a.and_(x86::edx, 1023);
            a.cvtsi2ss(x86::xmm0, x86::edx);
            a.mulss(x86::xmm0, x86::xmm0);
            a.addss(x86::xmm0, x86::xmm0);
            a.cvttss2si(x86::edx, x86::xmm0);
            a.add(x86::ebx, x86::edx);
        }) });
        named.push_back({ &program.X87, generator.kernel([&]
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

        const Label plain = generator.small(1);
        const Label bound = generator.small(1);
        const Label leanBound = generator.small(1);
        const Label hooked = generator.small(1);
        const Label returned = generator.small(1);
        named.push_back({ &program.CallPlain, generator.caller(plain) });
        named.push_back({ &program.CallBound, generator.caller(bound) });
        named.push_back({ &program.BoundTarget, bound });
        named.push_back({ &program.CallBoundLean, generator.caller(leanBound) });
        named.push_back({ &program.LeanBoundTarget, leanBound });
        named.push_back({ &program.CallHooked, generator.caller(hooked) });
        named.push_back({ &program.HookedTarget, hooked });
        named.push_back({ &program.CallReturned, generator.caller(returned) });
        named.push_back({ &program.ReturnedTarget, returned });
        const Label hookedInstruction = a.new_label();
        named.push_back({ &program.InstructionLoop, generator.kernel([&]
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
                picked.push_back(from[generator.pick(0, static_cast<std::uint32_t>(from.size()) - 1)]);
            }
            return picked;
        };
        const Label middleTable = generator.table(sample(middleLabels));
        const Label leafTable = generator.table(sample(leafLabels));
        std::vector<Label> rootCallees = middleLabels;
        rootCallees.insert(rootCallees.end(), leafLabels.begin(), leafLabels.end());
        for (const Label& label : rootLabels)
        {
            generator.function(label, rootCallees, middleTable);
        }
        for (const Label& label : middleLabels)
        {
            generator.function(label, leafLabels, leafTable);
        }
        for (const Label& label : leafLabels)
        {
            generator.function(label, {}, leafTable);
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

        generator.emitTables();
        check(code.flatten());
        check(code.resolve_cross_section_fixups());
        check(code.relocate_to_base(BenchmarkImage::TextAddress));
        const std::size_t size = code.code_size();
        if (size > BenchmarkImage::MostCode)
        {
            throw std::runtime_error("the generated code does not fit below .data");
        }
        program.Code.resize(size);
        check(code.copy_flattened_data(program.Code.data(), size, CopySectionFlags::kPadTargetBuffer));
        for (const auto& [address, label] : named)
        {
            *address = static_cast<guest::Address>(BenchmarkImage::TextAddress + code.label_offset_from_base(label));
        }
        program.Functions = roots + middles + leaves;
        program.Roots = roots;
        return program;
    }
}
