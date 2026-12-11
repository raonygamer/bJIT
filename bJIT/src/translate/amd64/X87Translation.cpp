#include "translate/amd64/X87Translation.hpp"

#include "execute/ThreadContext.hpp"
#include "execute/amd64/HostCall.hpp"
#include "lift/i386/X87Constant.hpp"
#include "translate/X87Helper.hpp"

#include <array>
#include <bit>
#include <cstring>

// The x87 as SSE2 on XMM8 and the context, instruction by instruction as the lifter defines
// it (lift/i386/X87.cpp) and aarch64's direct translation emits it. Arithmetic rounds in the
// guest's MXCSR, which translated code runs with, then to the control word's precision;
// FRNDINT and FIST round as its rounding control says, by ROUNDSD where the host has it.
// What has no instruction is an x87helpers function, called with ST(0) in the context.
namespace bjit::amd64translation
{
    using namespace asmjit;
    using namespace x87helpers;
    namespace constants = lift::x87constants;

    namespace
    {
        constexpr x86::Gp Context = x86::r15;
        constexpr x86::Vec ST0 = x86::xmm8;
        // TOP, once loadTop has it, and a physical register's number.
        constexpr x86::Gp TopIndex = x86::r14d;
        constexpr x86::Gp Physical = x86::r11d;

        x86::Mem field(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(Context, static_cast<std::int32_t>(offset), size);
        }

        void loadTop(x86::Assembler& a)
        {
            a.mov(TopIndex, field(offsetof(ThreadContext, FPUTop), 4));
        }

        void storeTop(x86::Assembler& a)
        {
            a.mov(field(offsetof(ThreadContext, FPUTop), 4), TopIndex);
        }

        // ST(index)'s register in the context, with TOP in TopIndex: ST(0)'s is stale while XMM8
        // holds it. Changes the flags for any other.
        x86::Mem slot(x86::Assembler& a, std::uint32_t index)
        {
            constexpr auto Offset = static_cast<std::int32_t>(offsetof(ThreadContext, DoubleFPR));
            if (index == 0)
            {
                return x86::qword_ptr(Context, TopIndex.r64(), 3, Offset);
            }
            a.lea(Physical, x86::ptr(TopIndex.r64(), static_cast<std::int32_t>(index)));
            a.and_(Physical, 7);
            return x86::qword_ptr(Context, Physical.r64(), 3, Offset);
        }

        // The tag of the physical register TopIndex names.
        void tag(x86::Assembler& a, bool valid)
        {
            const x86::Mem tags = field(offsetof(ThreadContext, FPUTags), 1);
            a.movzx(Physical, tags);
            valid ? a.bts(Physical, TopIndex) : a.btr(Physical, TopIndex);
            a.mov(tags, Physical.r8());
        }

        void popStack(x86::Assembler& a, std::uint32_t count)
        {
            loadTop(a);
            for (std::uint32_t i = 0; i < count; i++)
            {
                tag(a, false);
                a.lea(TopIndex, x86::ptr(TopIndex.r64(), 1));
                a.and_(TopIndex, 7);
            }
            storeTop(a);
            a.movsd(ST0, slot(a, 0));
        }

        class X87Translator
        {
        public:
            explicit X87Translator(InstructionSite& site) noexcept :
                m_Site(site),
                m_Assembler(site.assembler())
            {
            }

            bool translate();

        private:
            void loadTop()
            {
                amd64translation::loadTop(m_Assembler);
            }

            void storeTop()
            {
                amd64translation::storeTop(m_Assembler);
            }

            x86::Mem slot(std::uint32_t index)
            {
                return amd64translation::slot(m_Assembler, index);
            }

            void tag(bool valid)
            {
                amd64translation::tag(m_Assembler, valid);
            }

            // Pushes value, a scratch register.
            void push(const x86::Vec& value)
            {
                loadTop();
                m_Assembler.movsd(slot(0), ST0);
                m_Assembler.lea(TopIndex, x86::ptr(TopIndex.r64(), 7));
                m_Assembler.and_(TopIndex, 7);
                storeTop();
                tag(true);
                m_Assembler.movaps(ST0, value);
            }

            void pop(std::uint32_t count)
            {
                popStack(m_Assembler, count);
            }

            // Where the control word's precision control is 24 bits, value's significand
            // rounded to 24 bits, nearest even, in its integer bits, as FRoundPrecision does.
            // Changes R11, R14 and the flags.
            void precision(const x86::Vec& value)
            {
                Label done = m_Assembler.new_label();
                m_Assembler.test(field(offsetof(ThreadContext, FPUControl), 2), 0x300);
                m_Assembler.jnz(done);
                m_Assembler.movq(x86::r14, value);
                m_Assembler.mov(x86::r11, x86::r14);
                m_Assembler.shr(x86::r11, 29);
                m_Assembler.and_(x86::r11d, 1);
                m_Assembler.lea(x86::r14, x86::ptr(x86::r14, x86::r11, 0, 0x0FFFFFFF));
                m_Assembler.and_(x86::r14, -0x20000000);
                m_Assembler.movq(value, x86::r14);
                m_Assembler.bind(done);
            }

            // out = in rounded to an integer as the control word's rounding control says.
            // Changes R11 and the flags.
            void roundAsControl(const x86::Vec& out, const x86::Vec& in)
            {
                if (!m_Site.features().SSE41)
                {
                    const x86::Mem exchange = field(offsetof(ThreadContext, Exchange), 8);
                    m_Assembler.movsd(exchange, in);
                    callHelper(roundExchange, std::nullopt);
                    m_Assembler.movsd(out, exchange);
                    return;
                }
                // ROUNDSD's modes are RC's, and bit 3 keeps the precision exception quiet.
                constexpr std::uint32_t Quiet = 8;
                Label nearest = m_Assembler.new_label();
                Label down = m_Assembler.new_label();
                Label up = m_Assembler.new_label();
                Label done = m_Assembler.new_label();
                m_Assembler.movzx(Physical, field(offsetof(ThreadContext, FPUControl), 2));
                m_Assembler.shr(Physical, 10);
                m_Assembler.and_(Physical, 3);
                m_Assembler.jz(nearest);
                m_Assembler.cmp(Physical, 1);
                m_Assembler.je(down);
                m_Assembler.cmp(Physical, 2);
                m_Assembler.je(up);
                m_Assembler.roundsd(out, in, Quiet | 3);
                m_Assembler.jmp(done);
                m_Assembler.bind(nearest);
                m_Assembler.roundsd(out, in, Quiet);
                m_Assembler.jmp(done);
                m_Assembler.bind(down);
                m_Assembler.roundsd(out, in, Quiet | 1);
                m_Assembler.jmp(done);
                m_Assembler.bind(up);
                m_Assembler.roundsd(out, in, Quiet | 2);
                m_Assembler.bind(done);
            }

            // C3, C2 and C0 from UCOMISD's ZF, PF and CF, which are their bits 8 places
            // lower: 000 greater, 001 less, 100 equal, 111 unordered; C1 clear.
            void compareStatus()
            {
                const x86::Mem status = field(offsetof(ThreadContext, FPUStatus), 2);
                m_Assembler.pushfq();
                m_Assembler.pop(x86::r11);
                m_Assembler.and_(x86::r11d, 0x45);
                m_Assembler.shl(x86::r11d, 8);
                m_Assembler.and_(status, static_cast<std::uint16_t>(~ConditionBits));
                m_Assembler.or_(status, x86::r11w);
            }

            // Calls helper with the context's x87 there, and memory's host address where it
            // has one. A host call may change the general registers and the XMM registers its
            // convention lets it; those translated code keeps, but for the scratch ones and
            // ST(0), which is in the context meanwhile, and the flags wait on the stack.
            void callHelper(Helper helper, const std::optional<x86::Mem>& memory)
            {
                loadTop();
                m_Assembler.movsd(slot(0), ST0);
                if (memory)
                {
                    x86::Mem address = *memory;
                    address.set_size(0);
                    m_Assembler.lea(x86::r14, address);
                }
                m_Assembler.pushfq();
                const std::span<const std::uint8_t> general = amd64::hostClobberedGeneral();
                for (const std::uint8_t reg : general)
                {
                    m_Assembler.push(x86::gpq(reg));
                }
                std::array<std::uint8_t, 16> vectors{};
                std::uint32_t vectorCount = 0;
                for (const std::uint8_t reg : amd64::hostClobberedVector())
                {
                    if (reg < 8 || reg > 11)
                    {
                        vectors[vectorCount++] = reg;
                    }
                }
                // R13 is the host's to keep.
                m_Assembler.mov(x86::r13, x86::rsp);
                m_Assembler.and_(x86::rsp, -16);
                m_Assembler.sub(x86::rsp, static_cast<std::int32_t>(vectorCount * 16));
                for (std::uint32_t i = 0; i < vectorCount; i++)
                {
                    m_Assembler.movups(x86::ptr(x86::rsp, static_cast<std::int32_t>(i * 16)), x86::xmm(vectors[i]));
                }
                m_Assembler.mov(amd64::hostArgument(0), Context);
                if (memory)
                {
                    m_Assembler.mov(amd64::hostArgument(1), x86::r14);
                }
                else
                {
                    m_Assembler.xor_(amd64::hostArgument(1).r32(), amd64::hostArgument(1).r32());
                }
                m_Assembler.mov(x86::rax, reinterpret_cast<std::uint64_t>(helper));
                amd64::callHost(m_Assembler, x86::rax);
                for (std::uint32_t i = 0; i < vectorCount; i++)
                {
                    m_Assembler.movups(x86::xmm(vectors[i]), x86::ptr(x86::rsp, static_cast<std::int32_t>(i * 16)));
                }
                m_Assembler.mov(x86::rsp, x86::r13);
                for (auto reg = general.rbegin(); reg != general.rend(); ++reg)
                {
                    m_Assembler.pop(x86::gpq(*reg));
                }
                m_Assembler.popfq();
                loadTop();
                m_Assembler.movsd(ST0, slot(0));
            }

            // What changes the flags, between PUSHFQ and POPFQ where the guest's may be read
            // after the instruction.
            template <typename Emit>
            void kept(const Emit& emit)
            {
                const bool live = m_Site.flagsLiveAfter();
                if (live)
                {
                    m_Assembler.pushfq();
                }
                emit();
                if (live)
                {
                    m_Assembler.popfq();
                }
            }

            void loadReal(const x86::Mem& memory, std::uint32_t size, const x86::Vec& out)
            {
                size == 32 ? m_Assembler.cvtss2sd(out, memory) : m_Assembler.movsd(out, memory);
            }

            void loadInteger(const x86::Mem& memory, std::uint32_t size, const x86::Vec& out)
            {
                if (size == 16)
                {
                    m_Assembler.movsx(x86::r14d, memory);
                    m_Assembler.cvtsi2sd(out, x86::r14d);
                    return;
                }
                m_Assembler.cvtsi2sd(out, memory);
            }

            x86::Mem constant(std::uint64_t low, std::uint64_t high)
            {
                const std::array<std::uint64_t, 2> words = { low, high };
                std::array<std::byte, 16> bytes;
                std::memcpy(bytes.data(), words.data(), bytes.size());
                x86::Mem at = m_Site.constant(bytes, 16);
                at.set_size(16);
                return at;
            }

            InstructionSite& m_Site;
            x86::Assembler& m_Assembler;
        };

        bool X87Translator::translate()
        {
            const ZydisDecodedInstruction& instruction = m_Site.instruction();
            const ZydisMnemonic mnemonic = instruction.mnemonic;
            const ZydisDecodedOperand& first = m_Site.operand(0);
            const ZydisDecodedOperand& second = m_Site.operand(1);
            const std::uint32_t visible = instruction.operand_count_visible;
            const bool memory = visible >= 1 && first.type == ZYDIS_OPERAND_TYPE_MEMORY;
            // Addressed before anything changes, through what memoryOf emits.
            std::optional<x86::Mem> at;
            if (memory)
            {
                at = m_Site.memoryOf(first);
                if (!at)
                {
                    return false;
                }
            }

            const auto helperOn = [&](Helper helper, bool writes)
            {
                callHelper(helper, at);
                return !writes || !memory || m_Site.stored(first);
            };
            const auto pushConstant = [&](double value)
            {
                if (std::bit_cast<std::uint64_t>(value) == 0)
                {
                    m_Assembler.xorps(x86::xmm9, x86::xmm9);
                }
                else
                {
                    m_Assembler.movsd(x86::xmm9, constant(std::bit_cast<std::uint64_t>(value), 0));
                }
                kept([&]
                {
                    push(x86::xmm9);
                });
                return true;
            };
            // FADD and the others: ST(0) operation= memory, or the first register operation= the
            // second; reversed, the other way round.
            const auto arithmetic = [&](InstId id, bool reversed, bool integer, bool popAfter)
            {
                if (memory)
                {
                    integer ? loadInteger(*at, first.size, x86::xmm9) : loadReal(*at, first.size, x86::xmm9);
                    kept([&]
                    {
                        if (reversed)
                        {
                            m_Assembler.emit(id, x86::xmm9, ST0);
                            m_Assembler.movaps(ST0, x86::xmm9);
                        }
                        else
                        {
                            m_Assembler.emit(id, ST0, x86::xmm9);
                        }
                        precision(ST0);
                    });
                    return true;
                }
                const std::uint32_t target = stackIndex(first.reg.value);
                const std::uint32_t source = stackIndex(second.reg.value);
                kept([&]
                {
                    loadTop();
                    if (target == 0)
                    {
                        x86::Vec value = ST0;
                        if (source != 0)
                        {
                            m_Assembler.movsd(x86::xmm9, slot(source));
                            value = x86::xmm9;
                        }
                        if (reversed)
                        {
                            m_Assembler.movaps(x86::xmm10, value);
                            m_Assembler.emit(id, x86::xmm10, ST0);
                            m_Assembler.movaps(ST0, x86::xmm10);
                        }
                        else
                        {
                            m_Assembler.emit(id, ST0, value);
                        }
                        precision(ST0);
                    }
                    else
                    {
                        m_Assembler.movsd(x86::xmm9, slot(target));
                        if (reversed)
                        {
                            m_Assembler.movaps(x86::xmm10, ST0);
                            m_Assembler.emit(id, x86::xmm10, x86::xmm9);
                            m_Assembler.movaps(x86::xmm9, x86::xmm10);
                        }
                        else
                        {
                            m_Assembler.emit(id, x86::xmm9, ST0);
                        }
                        precision(x86::xmm9);
                        loadTop();
                        m_Assembler.movsd(slot(target), x86::xmm9);
                    }
                    if (popAfter)
                    {
                        pop(1);
                    }
                });
                return true;
            };
            // FCOM and the others: ST(0) against memory, a register, ST(1) or zero.
            const auto compare = [&](bool integer, std::uint32_t pops)
            {
                if (memory)
                {
                    integer ? loadInteger(*at, first.size, x86::xmm9) : loadReal(*at, first.size, x86::xmm9);
                }
                kept([&]
                {
                    if (mnemonic == ZYDIS_MNEMONIC_FTST)
                    {
                        m_Assembler.xorps(x86::xmm9, x86::xmm9);
                        m_Assembler.ucomisd(ST0, x86::xmm9);
                    }
                    else if (memory)
                    {
                        m_Assembler.ucomisd(ST0, x86::xmm9);
                    }
                    else
                    {
                        const std::uint32_t index = visible >= 1 ? stackIndex(first.reg.value) : 1;
                        loadTop();
                        index == 0 ? m_Assembler.ucomisd(ST0, ST0) : m_Assembler.ucomisd(ST0, slot(index));
                    }
                    compareStatus();
                    if (pops != 0)
                    {
                        pop(pops);
                    }
                });
                return true;
            };
            // FCOMI and the others: into EFLAGS as UCOMISD sets them, all of the arithmetic
            // flags, so nothing keeps the guest's. Popping first, as popping changes them.
            const auto compareIntoFlags = [&](bool popAfter)
            {
                const std::uint32_t index = stackIndex(second.reg.value);
                loadTop();
                if (!popAfter)
                {
                    index == 0 ? m_Assembler.ucomisd(ST0, ST0) : m_Assembler.ucomisd(ST0, slot(index));
                    return true;
                }
                index == 0 ? m_Assembler.movaps(x86::xmm9, ST0) : m_Assembler.movsd(x86::xmm9, slot(index));
                m_Assembler.movaps(x86::xmm10, ST0);
                pop(1);
                m_Assembler.ucomisd(x86::xmm10, x86::xmm9);
                return true;
            };
            // FST and FSTP to memory, single or double, or to a register.
            const auto storeReal = [&](bool popAfter)
            {
                if (memory)
                {
                    if (first.size == 32)
                    {
                        m_Assembler.cvtsd2ss(x86::xmm9, ST0);
                        m_Assembler.movss(*at, x86::xmm9);
                    }
                    else
                    {
                        m_Assembler.movsd(*at, ST0);
                    }
                    if (!m_Site.stored(first))
                    {
                        return false;
                    }
                    if (popAfter)
                    {
                        kept([&]
                        {
                            pop(1);
                        });
                    }
                    return true;
                }
                const std::uint32_t index = stackIndex(first.reg.value);
                if (index == 0 && !popAfter)
                {
                    return true;
                }
                kept([&]
                {
                    if (index != 0)
                    {
                        loadTop();
                        m_Assembler.movsd(slot(index), ST0);
                    }
                    if (popAfter)
                    {
                        pop(1);
                    }
                });
                return true;
            };
            // FIST, FISTP and FISTTP: rounded as the control word says, or truncated. Out of
            // range, the integer indefinite: CVTTSD2SI's for 32 and 64 bits, 0x8000 for 16.
            const auto storeInteger = [&](bool popAfter, bool truncate)
            {
                const std::uint32_t size = first.size;
                const x86::Gp value = size == 64 ? x86::r14 : x86::r14d;
                kept([&]
                {
                    x86::Vec source = ST0;
                    if (!truncate)
                    {
                        roundAsControl(x86::xmm9, ST0);
                        source = x86::xmm9;
                    }
                    m_Assembler.cvttsd2si(value, source);
                    if (size == 16)
                    {
                        m_Assembler.movsx(x86::r11d, x86::r14w);
                        m_Assembler.cmp(x86::r11d, x86::r14d);
                        m_Assembler.mov(x86::r11d, 0x8000);
                        m_Assembler.cmovne(x86::r14d, x86::r11d);
                    }
                });
                m_Assembler.mov(*at, size == 16 ? x86::r14w : value);
                if (!m_Site.stored(first))
                {
                    return false;
                }
                if (popAfter)
                {
                    kept([&]
                    {
                        pop(1);
                    });
                }
                return true;
            };
            // FSQRT, FABS and FCHS on ST(0); FSQRT rounds, the others are exact.
            const auto unary = [&](InstId id, std::uint64_t mask)
            {
                if (id == x86::Inst::kIdSqrtsd)
                {
                    kept([&]
                    {
                        m_Assembler.sqrtsd(ST0, ST0);
                        precision(ST0);
                    });
                    return true;
                }
                m_Assembler.emit(id, ST0, constant(mask, mask));
                return true;
            };
            // FINCSTP and FDECSTP: TOP moves, the tags stay.
            const auto shiftTop = [&](std::int32_t by)
            {
                kept([&]
                {
                    loadTop();
                    m_Assembler.movsd(slot(0), ST0);
                    m_Assembler.lea(TopIndex, x86::ptr(TopIndex.r64(), by & 7));
                    m_Assembler.and_(TopIndex, 7);
                    storeTop();
                    m_Assembler.movsd(ST0, slot(0));
                });
                return true;
            };

            switch (mnemonic)
            {
            case ZYDIS_MNEMONIC_FWAIT:
            case ZYDIS_MNEMONIC_FNOP:
            case ZYDIS_MNEMONIC_FNCLEX:
                return true;
            case ZYDIS_MNEMONIC_FFREE: {
                const std::uint32_t index = stackIndex(first.reg.value);
                kept([&]
                {
                    loadTop();
                    m_Assembler.lea(TopIndex, x86::ptr(TopIndex.r64(), static_cast<std::int32_t>(index)));
                    m_Assembler.and_(TopIndex, 7);
                    tag(false);
                });
                return true;
            }
            case ZYDIS_MNEMONIC_FNINIT:
                // The registers keep their values, and ST(0) becomes register 0.
                loadTop();
                m_Assembler.movsd(slot(0), ST0);
                m_Assembler.mov(field(offsetof(ThreadContext, FPUControl), 2), InitialControl);
                m_Assembler.mov(field(offsetof(ThreadContext, FPUStatus), 2), 0);
                m_Assembler.mov(field(offsetof(ThreadContext, FPUTop), 4), 0);
                m_Assembler.mov(field(offsetof(ThreadContext, FPUTags), 1), 0);
                m_Assembler.movsd(ST0, field(offsetof(ThreadContext, DoubleFPR), 8));
                return true;
            case ZYDIS_MNEMONIC_FLD:
                if (memory && first.size == 80)
                {
                    return helperOn(loadExtended, false);
                }
                if (memory)
                {
                    loadReal(*at, first.size, x86::xmm9);
                    kept([&]
                    {
                        push(x86::xmm9);
                    });
                    return true;
                }
                kept([&]
                {
                    const std::uint32_t index = stackIndex(first.reg.value);
                    loadTop();
                    index == 0 ? m_Assembler.movaps(x86::xmm9, ST0) : m_Assembler.movsd(x86::xmm9, slot(index));
                    push(x86::xmm9);
                });
                return true;
            case ZYDIS_MNEMONIC_FILD:
                loadInteger(*at, first.size, x86::xmm9);
                kept([&]
                {
                    push(x86::xmm9);
                });
                return true;
            case ZYDIS_MNEMONIC_FBLD:
                return helperOn(loadDecimal, false);
            case ZYDIS_MNEMONIC_FLD1:
                return pushConstant(constants::One);
            case ZYDIS_MNEMONIC_FLDZ:
                return pushConstant(constants::Zero);
            case ZYDIS_MNEMONIC_FLDPI:
                return pushConstant(constants::Pi);
            case ZYDIS_MNEMONIC_FLDL2E:
                return pushConstant(constants::Log2E);
            case ZYDIS_MNEMONIC_FLDL2T:
                return pushConstant(constants::Log2Ten);
            case ZYDIS_MNEMONIC_FLDLG2:
                return pushConstant(constants::Log10Two);
            case ZYDIS_MNEMONIC_FLDLN2:
                return pushConstant(constants::Ln2);
            case ZYDIS_MNEMONIC_FST:
            case ZYDIS_MNEMONIC_FSTP:
                if (memory && first.size == 80)
                {
                    return helperOn(mnemonic == ZYDIS_MNEMONIC_FSTP ? storeExtendedPop : storeExtended, true);
                }
                return storeReal(mnemonic == ZYDIS_MNEMONIC_FSTP);
            case ZYDIS_MNEMONIC_FIST:
                return storeInteger(false, false);
            case ZYDIS_MNEMONIC_FISTP:
                return storeInteger(true, false);
            case ZYDIS_MNEMONIC_FISTTP:
                return storeInteger(true, true);
            case ZYDIS_MNEMONIC_FBSTP:
                return helperOn(storeDecimalPop, true);
            case ZYDIS_MNEMONIC_FADD:
            case ZYDIS_MNEMONIC_FADDP:
            case ZYDIS_MNEMONIC_FIADD:
                return arithmetic(x86::Inst::kIdAddsd, false, mnemonic == ZYDIS_MNEMONIC_FIADD, mnemonic == ZYDIS_MNEMONIC_FADDP);
            case ZYDIS_MNEMONIC_FSUB:
            case ZYDIS_MNEMONIC_FSUBP:
            case ZYDIS_MNEMONIC_FISUB:
                return arithmetic(x86::Inst::kIdSubsd, false, mnemonic == ZYDIS_MNEMONIC_FISUB, mnemonic == ZYDIS_MNEMONIC_FSUBP);
            case ZYDIS_MNEMONIC_FSUBR:
            case ZYDIS_MNEMONIC_FSUBRP:
            case ZYDIS_MNEMONIC_FISUBR:
                return arithmetic(x86::Inst::kIdSubsd, true, mnemonic == ZYDIS_MNEMONIC_FISUBR, mnemonic == ZYDIS_MNEMONIC_FSUBRP);
            case ZYDIS_MNEMONIC_FMUL:
            case ZYDIS_MNEMONIC_FMULP:
            case ZYDIS_MNEMONIC_FIMUL:
                return arithmetic(x86::Inst::kIdMulsd, false, mnemonic == ZYDIS_MNEMONIC_FIMUL, mnemonic == ZYDIS_MNEMONIC_FMULP);
            case ZYDIS_MNEMONIC_FDIV:
            case ZYDIS_MNEMONIC_FDIVP:
            case ZYDIS_MNEMONIC_FIDIV:
                return arithmetic(x86::Inst::kIdDivsd, false, mnemonic == ZYDIS_MNEMONIC_FIDIV, mnemonic == ZYDIS_MNEMONIC_FDIVP);
            case ZYDIS_MNEMONIC_FDIVR:
            case ZYDIS_MNEMONIC_FDIVRP:
            case ZYDIS_MNEMONIC_FIDIVR:
                return arithmetic(x86::Inst::kIdDivsd, true, mnemonic == ZYDIS_MNEMONIC_FIDIVR, mnemonic == ZYDIS_MNEMONIC_FDIVRP);
            case ZYDIS_MNEMONIC_FCOM:
            case ZYDIS_MNEMONIC_FUCOM:
            case ZYDIS_MNEMONIC_FTST:
                return compare(false, 0);
            case ZYDIS_MNEMONIC_FCOMP:
            case ZYDIS_MNEMONIC_FUCOMP:
                return compare(false, 1);
            case ZYDIS_MNEMONIC_FCOMPP:
            case ZYDIS_MNEMONIC_FUCOMPP:
                return compare(false, 2);
            case ZYDIS_MNEMONIC_FICOM:
                return compare(true, 0);
            case ZYDIS_MNEMONIC_FICOMP:
                return compare(true, 1);
            case ZYDIS_MNEMONIC_FCOMI:
            case ZYDIS_MNEMONIC_FUCOMI:
                return compareIntoFlags(false);
            case ZYDIS_MNEMONIC_FCOMIP:
            case ZYDIS_MNEMONIC_FUCOMIP:
                return compareIntoFlags(true);
            case ZYDIS_MNEMONIC_FNSTSW:
                kept([&]
                {
                    loadTop();
                    m_Assembler.shl(TopIndex, TopShift);
                    m_Assembler.or_(TopIndex.r16(), field(offsetof(ThreadContext, FPUStatus), 2));
                });
                if (memory)
                {
                    m_Assembler.mov(*at, x86::r14w);
                    return m_Site.stored(first);
                }
                m_Assembler.mov(x86::ax, x86::r14w);
                return true;
            case ZYDIS_MNEMONIC_FNSTCW:
                m_Assembler.mov(x86::r14w, field(offsetof(ThreadContext, FPUControl), 2));
                m_Assembler.mov(*at, x86::r14w);
                return m_Site.stored(first);
            case ZYDIS_MNEMONIC_FLDCW:
                // The bits FLDCW keeps, and the reserved bit 6, which reads as set.
                m_Assembler.movzx(x86::r14d, *at);
                kept([&]
                {
                    m_Assembler.and_(x86::r14d, 0x1F3F);
                    m_Assembler.or_(x86::r14d, 0x40);
                });
                m_Assembler.mov(field(offsetof(ThreadContext, FPUControl), 2), x86::r14w);
                return true;
            case ZYDIS_MNEMONIC_FNSTENV:
                return helperOn(storeEnvironment, true);
            case ZYDIS_MNEMONIC_FLDENV:
                return helperOn(loadEnvironment, false);
            case ZYDIS_MNEMONIC_FNSAVE:
                return helperOn(save, true);
            case ZYDIS_MNEMONIC_FRSTOR:
                return helperOn(restore, false);
            case ZYDIS_MNEMONIC_FABS:
                return unary(x86::Inst::kIdAndps, ~(std::uint64_t{ 1 } << 63));
            case ZYDIS_MNEMONIC_FCHS:
                return unary(x86::Inst::kIdXorps, std::uint64_t{ 1 } << 63);
            case ZYDIS_MNEMONIC_FSQRT:
                return unary(x86::Inst::kIdSqrtsd, 0);
            case ZYDIS_MNEMONIC_FRNDINT:
                kept([&]
                {
                    roundAsControl(ST0, ST0);
                });
                return true;
            case ZYDIS_MNEMONIC_FSIN:
                return helperOn(sine, false);
            case ZYDIS_MNEMONIC_FCOS:
                return helperOn(cosine, false);
            case ZYDIS_MNEMONIC_FSINCOS:
                return helperOn(sineCosine, false);
            case ZYDIS_MNEMONIC_FPTAN:
                return helperOn(tangent, false);
            case ZYDIS_MNEMONIC_FPATAN:
                return helperOn(arcTangent, false);
            case ZYDIS_MNEMONIC_FYL2X:
                return helperOn(logarithm, false);
            case ZYDIS_MNEMONIC_FYL2XP1:
                return helperOn(logarithmPlusOne, false);
            case ZYDIS_MNEMONIC_F2XM1:
                return helperOn(exponentMinusOne, false);
            case ZYDIS_MNEMONIC_FSCALE:
                return helperOn(scale, false);
            case ZYDIS_MNEMONIC_FPREM:
                return helperOn(partialRemainder, false);
            case ZYDIS_MNEMONIC_FPREM1:
                return helperOn(partialRemainderNearest, false);
            case ZYDIS_MNEMONIC_FXAM:
                return helperOn(examine, false);
            case ZYDIS_MNEMONIC_FXCH: {
                const std::uint32_t index = stackIndex(first.reg.value);
                if (index == 0)
                {
                    return true;
                }
                kept([&]
                {
                    loadTop();
                    const x86::Mem other = slot(index);
                    m_Assembler.movsd(x86::xmm9, other);
                    m_Assembler.movsd(other, ST0);
                    m_Assembler.movaps(ST0, x86::xmm9);
                });
                return true;
            }
            case ZYDIS_MNEMONIC_FINCSTP:
                return shiftTop(1);
            case ZYDIS_MNEMONIC_FDECSTP:
                return shiftTop(-1);
            case ZYDIS_MNEMONIC_FFREEP:
                kept([&]
                {
                    pop(1);
                });
                return true;
            case ZYDIS_MNEMONIC_FCMOVB:
            case ZYDIS_MNEMONIC_FCMOVNB:
            case ZYDIS_MNEMONIC_FCMOVE:
            case ZYDIS_MNEMONIC_FCMOVNE:
            case ZYDIS_MNEMONIC_FCMOVBE:
            case ZYDIS_MNEMONIC_FCMOVNBE:
            case ZYDIS_MNEMONIC_FCMOVU:
            case ZYDIS_MNEMONIC_FCMOVNU: {
                // The condition is read before anything changes the flags.
                const std::uint32_t index = stackIndex(second.reg.value);
                if (index == 0)
                {
                    return true;
                }
                const auto condition = static_cast<x86::CondCode>(moveCondition(mnemonic));
                kept([&]
                {
                    Label skip = m_Assembler.new_label();
                    m_Assembler.j(x86::negate_cond(condition), skip);
                    loadTop();
                    m_Assembler.movsd(ST0, slot(index));
                    m_Assembler.bind(skip);
                });
                return true;
            }
            default:
                return false;
            }
        }
    }

    bool isX87(const ZydisDecodedInstruction& instruction)
    {
        return instruction.meta.category == ZYDIS_CATEGORY_X87_ALU || instruction.meta.isa_ext == ZYDIS_ISA_EXT_X87;
    }

    bool translateX87(InstructionSite& site)
    {
        return X87Translator(site).translate();
    }

    void popX87(x86::Assembler& assembler, std::uint32_t count)
    {
        popStack(assembler, count);
    }
}
