#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>

// Translation rules' bIL form: what TranslationRule::translateIR emits, lifted in place of
// the instructions the rule took, through the lifter's own ways with guest state.
namespace bjit::lift
{
    using bil::Opcode;
    using bil::Type;
    using bil::Value;

    namespace
    {
        constexpr Type TypeTable[] = { Type::I1, Type::I8, Type::I16, Type::I32, Type::I64, Type::F32, Type::F64, Type::F80 };

        // What an operation takes and gives.
        enum class Shape : std::uint8_t
        {
            // Of one or two integers, of their type.
            IntegerUnary,
            IntegerBinary,
            // An I1 of two integers.
            IntegerComparison,
            FloatUnary,
            FloatBinary,
            // Rounding in the guest's environment.
            RoundedUnary,
            RoundedBinary,
            FloatComparison
        };

        struct OperationForm
        {
            Opcode Code;
            Shape Kind;
        };

        // By IROperation.
        constexpr OperationForm OperationTable[] = {
            { Opcode::Add, Shape::IntegerBinary },
            { Opcode::Sub, Shape::IntegerBinary },
            { Opcode::Mul, Shape::IntegerBinary },
            { Opcode::And, Shape::IntegerBinary },
            { Opcode::Or, Shape::IntegerBinary },
            { Opcode::Xor, Shape::IntegerBinary },
            { Opcode::ShiftLeft, Shape::IntegerBinary },
            { Opcode::ShiftRight, Shape::IntegerBinary },
            { Opcode::ShiftRightArithmetic, Shape::IntegerBinary },
            { Opcode::Neg, Shape::IntegerUnary },
            { Opcode::Not, Shape::IntegerUnary },
            { Opcode::Equal, Shape::IntegerComparison },
            { Opcode::NotEqual, Shape::IntegerComparison },
            { Opcode::LessUnsigned, Shape::IntegerComparison },
            { Opcode::LessEqualUnsigned, Shape::IntegerComparison },
            { Opcode::LessSigned, Shape::IntegerComparison },
            { Opcode::LessEqualSigned, Shape::IntegerComparison },
            { Opcode::FAdd, Shape::RoundedBinary },
            { Opcode::FSub, Shape::RoundedBinary },
            { Opcode::FMul, Shape::RoundedBinary },
            { Opcode::FDiv, Shape::RoundedBinary },
            { Opcode::FNeg, Shape::FloatUnary },
            { Opcode::FAbs, Shape::FloatUnary },
            { Opcode::FSqrt, Shape::RoundedUnary },
            { Opcode::FSin, Shape::FloatUnary },
            { Opcode::FCos, Shape::FloatUnary },
            { Opcode::FCmpEqual, Shape::FloatComparison },
            { Opcode::FCmpLess, Shape::FloatComparison },
            { Opcode::FCmpLessEqual, Shape::FloatComparison },
            { Opcode::FCmpUnordered, Shape::FloatComparison },
        };

        // By IRConversion.
        constexpr Opcode ConversionTable[] = { Opcode::ZeroExtend, Opcode::SignExtend, Opcode::Truncate, Opcode::FloatToInt, Opcode::IntToFloat, Opcode::FConvert, Opcode::Bitcast };

        constexpr bool isInteger(Type type)
        {
            return type == Type::I1 || type == Type::I8 || type == Type::I16 || type == Type::I32 || type == Type::I64;
        }

        constexpr bool isFloat(Type type)
        {
            return type == Type::F32 || type == Type::F64 || type == Type::F80;
        }

        // Whether a value of type from may be converted to type to, by IRConversion.
        using ConversionCheck = bool (*)(Type from, Type to);

        constexpr ConversionCheck ConversionCheckTable[] = {
            [](Type from, Type to)
        {
            return isInteger(from) && isInteger(to) && bil::bitWidth(to) > bil::bitWidth(from);
        },
            [](Type from, Type to)
        {
            return isInteger(from) && isInteger(to) && bil::bitWidth(to) > bil::bitWidth(from);
        },
            [](Type from, Type to)
        {
            return isInteger(from) && isInteger(to) && bil::bitWidth(to) < bil::bitWidth(from);
        },
            [](Type from, Type to)
        {
            return isFloat(from) && (to == Type::I32 || to == Type::I64);
        },
            [](Type from, Type to)
        {
            return (from == Type::I32 || from == Type::I64) && isFloat(to);
        },
            [](Type from, Type to)
        {
            return isFloat(from) && isFloat(to) && from != to;
        },
            [](Type from, Type to)
        {
            return from != to && from != Type::I1 && to != Type::I1 && bil::bitWidth(from) == bil::bitWidth(to);
        },
        };

        bool isGeneralRegister(ZydisRegister reg)
        {
            const ZydisRegisterClass kind = ZydisRegisterGetClass(reg);
            return kind == ZYDIS_REGCLASS_GPR8 || kind == ZYDIS_REGCLASS_GPR16 || kind == ZYDIS_REGCLASS_GPR32;
        }

        // A memory operand through the guest's flat segments or FS, of 32-bit registers.
        bool isGuestMemory(const ZydisDecodedOperand& operand)
        {
            const auto addressing = [](ZydisRegister reg)
            {
                return reg == ZYDIS_REGISTER_NONE || ZydisRegisterGetClass(reg) == ZYDIS_REGCLASS_GPR32;
            };
            return operand.type == ZYDIS_OPERAND_TYPE_MEMORY && operand.mem.type == ZYDIS_MEMOP_TYPE_MEM && operand.mem.segment != ZYDIS_REGISTER_GS && addressing(operand.mem.base) && addressing(operand.mem.index);
        }
    }

    // A rule's IREmitter, on the lifter at the rule's first instruction. Values the rule did
    // not compute, or of types their operation does not take, make its bIL invalid, and the
    // lifter then drops it.
    class RuleLifting final : public IREmitter
    {
    public:
        RuleLifting(Lifter& lifter, const TranslationContext& context) noexcept :
            m_Lifter(lifter),
            m_Context(context),
            m_First(static_cast<std::uint32_t>(lifter.m_Block.Operations.size()))
        {
        }

        std::span<const DecodedInstruction> block() const noexcept override
        {
            return m_Context.block();
        }

        std::uint32_t index() const noexcept override
        {
            return m_Context.index();
        }

        bool based() const noexcept override
        {
            return m_Context.based();
        }

        bool flagsLiveAfter(std::uint32_t count) const override
        {
            return m_Context.flagsLiveAfter(count);
        }

        // The guest's environment a float operation of these types rounds in: the x87's control
        // word or MXCSR.
        Value environment(Type operand, Type result)
        {
            return b().getState(bil::environmentType(operand, result) == Type::I16 ? slots::FPUControl : slots::MXCSR);
        }

        IRValue constant(IRType type, std::uint64_t bits) override
        {
            if (!usable())
            {
                return invalid();
            }
            return wrap(b().constant(typeOf(type), bits));
        }

        IRValue unary(IROperation operation, IRValue value) override
        {
            const OperationForm& form = OperationTable[static_cast<std::size_t>(operation)];
            const bool integer = form.Kind == Shape::IntegerUnary;
            if (!usable() || (!integer && form.Kind != Shape::FloatUnary && form.Kind != Shape::RoundedUnary) || !owns(value) || !(integer ? isInteger(typeOf(value)) : isFloat(typeOf(value))))
            {
                return invalid();
            }
            if (form.Kind == Shape::RoundedUnary)
            {
                return wrap(b().emit(form.Code, typeOf(value), { unwrap(value), environment(typeOf(value), typeOf(value)) }));
            }
            return wrap(b().unary(form.Code, unwrap(value)));
        }

        IRValue binary(IROperation operation, IRValue left, IRValue right) override
        {
            const OperationForm& form = OperationTable[static_cast<std::size_t>(operation)];
            if (!usable() || !owns(left) || !owns(right) || typeOf(left) != typeOf(right) || form.Kind == Shape::IntegerUnary || form.Kind == Shape::FloatUnary || form.Kind == Shape::RoundedUnary)
            {
                return invalid();
            }
            const bool integer = form.Kind == Shape::IntegerBinary || form.Kind == Shape::IntegerComparison;
            if (!(integer ? isInteger(typeOf(left)) : isFloat(typeOf(left))))
            {
                return invalid();
            }
            if (form.Kind == Shape::IntegerComparison || form.Kind == Shape::FloatComparison)
            {
                return wrap(b().compare(form.Code, unwrap(left), unwrap(right)));
            }
            if (form.Kind == Shape::RoundedBinary)
            {
                return wrap(b().emit(form.Code, typeOf(left), { unwrap(left), unwrap(right), environment(typeOf(left), typeOf(left)) }));
            }
            return wrap(b().binary(form.Code, unwrap(left), unwrap(right)));
        }

        IRValue select(IRValue condition, IRValue ifSet, IRValue otherwise) override
        {
            if (!usable() || !owns(condition) || !owns(ifSet) || !owns(otherwise) || typeOf(condition) != Type::I1 || typeOf(ifSet) != typeOf(otherwise))
            {
                return invalid();
            }
            return wrap(b().select(unwrap(condition), unwrap(ifSet), unwrap(otherwise)));
        }

        IRValue convert(IRConversion conversion, IRType type, IRValue value) override
        {
            if (!usable() || !owns(value) || !ConversionCheckTable[static_cast<std::size_t>(conversion)](typeOf(value), typeOf(type)))
            {
                return invalid();
            }
            const Opcode code = ConversionTable[static_cast<std::size_t>(conversion)];
            if (code == Opcode::FConvert)
            {
                return wrap(b().emit(code, typeOf(type), { unwrap(value), environment(typeOf(value), typeOf(type)) }));
            }
            return wrap(b().convert(code, typeOf(type), unwrap(value)));
        }

        IRValue round(IRValue value, IRRounding rounding) override
        {
            if (!usable() || !owns(value) || !isFloat(typeOf(value)))
            {
                return invalid();
            }
            const Value mode = b().constant(Type::I32, static_cast<std::uint64_t>(rounding));
            return wrap(b().emit(Opcode::FRound, typeOf(value), { unwrap(value), mode }));
        }

        IRValue readRegister(ZydisRegister reg) override
        {
            if (!usable() || !isGeneralRegister(reg))
            {
                return invalid();
            }
            return wrap(m_Lifter.readRegister(reg));
        }

        void writeRegister(ZydisRegister reg, IRValue value) override
        {
            if (!usable() || !isGeneralRegister(reg) || !owns(value) || bil::bitWidth(typeOf(value)) != ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LEGACY_32, reg) || !isInteger(typeOf(value)))
            {
                m_Valid = false;
                return;
            }
            m_Lifter.writeRegister(reg, unwrap(value));
        }

        IRValue readX87(std::uint32_t index) override
        {
            if (!usable() || index >= 8)
            {
                return invalid();
            }
            return wrap(m_Lifter.readStack(m_Lifter.stackTop(), index));
        }

        void writeX87(std::uint32_t index, IRValue value) override
        {
            if (!usable() || index >= 8 || !owns(value) || typeOf(value) != Type::F80)
            {
                m_Valid = false;
                return;
            }
            m_Lifter.writeStack(m_Lifter.stackTop(), index, unwrap(value));
        }

        void pushX87(IRValue value) override
        {
            if (!usable() || !owns(value) || typeOf(value) != Type::F80)
            {
                m_Valid = false;
                return;
            }
            m_Lifter.pushStack(unwrap(value));
        }

        void popX87(std::uint32_t count) override
        {
            if (!usable() || count > 8)
            {
                m_Valid = false;
                return;
            }
            m_Lifter.popStack(m_Lifter.stackTop(), count);
        }

        IRValue load(IRType type, const ZydisDecodedOperand& memory) override
        {
            if (!usable() || !isGuestMemory(memory) || bil::bitWidth(typeOf(type)) != memory.size || type == IRType::I1)
            {
                return invalid();
            }
            return wrap(b().load(typeOf(type), m_Lifter.address(memory), Lifter::ordering(memory)));
        }

        void store(const ZydisDecodedOperand& memory, IRValue value) override
        {
            if (!usable() || !isGuestMemory(memory) || !owns(value) || bil::bitWidth(typeOf(value)) != memory.size || typeOf(value) == Type::I1)
            {
                m_Valid = false;
                return;
            }
            b().store(m_Lifter.address(memory), unwrap(value), Lifter::ordering(memory));
        }

        void jumpTo(Address address) override
        {
            if (!usable())
            {
                m_Valid = false;
                return;
            }
            b().jump(address);
            m_Ended = true;
        }

        void returnFromFunction(std::uint16_t release) override
        {
            if (!usable())
            {
                m_Valid = false;
                return;
            }
            const Value target = m_Lifter.pop(32);
            if (release != 0)
            {
                b().setState(slots::ESP, b().binary(Opcode::Add, b().getState(slots::ESP), m_Lifter.constant(32, release)));
            }
            b().returnTo(target);
            m_Ended = true;
        }

        bool valid() const noexcept
        {
            return m_Valid;
        }

        bool ended() const noexcept
        {
            return m_Ended;
        }

    private:
        bil::Builder& b() noexcept
        {
            return m_Lifter.b();
        }

        // Whether the rule may still emit: its bIL is valid so far and has not ended.
        bool usable()
        {
            m_Valid = m_Valid && !m_Ended;
            return m_Valid;
        }

        static Type typeOf(IRType type)
        {
            return TypeTable[static_cast<std::size_t>(type)];
        }

        Type typeOf(IRValue value) const
        {
            return m_Lifter.m_Block.Operations[value.Index].DataType;
        }

        // Whether value is one the rule computed.
        bool owns(IRValue value) const
        {
            return value.Index >= m_First && value.Index < m_Lifter.m_Block.Operations.size();
        }

        IRValue invalid()
        {
            m_Valid = false;
            return IRValue{ .Index = 0 };
        }

        static IRValue wrap(Value value)
        {
            return IRValue{ .Index = value.Index };
        }

        static Value unwrap(IRValue value)
        {
            return Value{ .Index = value.Index };
        }

        Lifter& m_Lifter;
        const TranslationContext& m_Context;
        std::uint32_t m_First;
        bool m_Valid = true;
        bool m_Ended = false;
    };

    std::optional<Outcome> Lifter::liftRule(std::span<const DecodedInstruction> instructions, const RuleRun& run)
    {
        const std::size_t mark = m_Block.Operations.size();
        m_Decoded = &instructions[run.Index];
        m_Builder.setSource(address());
        RuleLifting emitter(*this, *run.Context);
        const bool emitted = run.Rule->translateIR(emitter, run.Count);
        const bool lastEnds = endsBlock(instructions[run.Index + run.Count - 1].Instruction);
        if (!emitted || !emitter.valid() || (lastEnds && !emitter.ended()))
        {
            m_Block.Operations.resize(mark);
            return std::nullopt;
        }
        return emitter.ended() ? Outcome::EndBlock : Outcome::Continue;
    }

    bool Lifter::liftRun(std::span<const DecodedInstruction> instructions, const RuleRun& run)
    {
        const DecodedInstruction& first = instructions[run.Index];
        m_Block.Start = first.Address;
        m_Builder.setSource(first.Address);
        if (first.barrier())
        {
            b().barrier();
        }
        const std::optional<Outcome> outcome = liftRule(instructions, run);
        if (!outcome)
        {
            m_Block.Operations.clear();
            return false;
        }
        if (*outcome == Outcome::Continue)
        {
            b().jump(instructions[run.Index + run.Count - 1].next());
        }
        return true;
    }
}
