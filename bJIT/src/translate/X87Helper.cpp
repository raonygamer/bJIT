#include "translate/X87Helper.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>

namespace bjit::x87helpers
{
    namespace
    {
        // The control word's bits FLDCW keeps, and its reserved bit 6, which reads as set.
        constexpr std::uint16_t ControlKept = 0x1F3F;
        constexpr std::uint16_t ControlSet = 0x0040;

        void setConditions(ThreadContext& context, std::uint16_t bits)
        {
            context.FPUStatus = static_cast<std::uint16_t>((context.FPUStatus & ~ConditionBits) | bits);
        }

        bool valid(const ThreadContext& context, std::uint32_t physical)
        {
            return ((context.FPUTags >> (physical & 7)) & 1) != 0;
        }

        // FPREM and FPREM1: the remainder, complete, with the quotient's low three bits in
        // C0, C3 and C1.
        void remainder(ThreadContext& context, bool nearest)
        {
            const double dividend = st(context, 0);
            const double divisor = st(context, 1);
            int quotient = 0;
            double result;
            if (nearest)
            {
                result = std::remquo(dividend, divisor, &quotient);
            }
            else
            {
                result = std::fmod(dividend, divisor);
                const double whole = std::trunc(dividend / divisor);
                quotient = std::isfinite(whole) ? static_cast<int>(std::fmod(std::fabs(whole), 8.0)) : 0;
            }
            st(context, 0) = result;
            const auto q = static_cast<std::uint32_t>(std::abs(quotient));
            std::uint16_t bits = 0;
            bits |= (q & 1) != 0 ? C1 : 0;
            bits |= (q & 2) != 0 ? C3 : 0;
            bits |= (q & 4) != 0 ? C0 : 0;
            setConditions(context, bits);
        }

        // A register's two bits in the tag word: 00 a value, 01 zero, 10 NaN, infinity or
        // denormal, 11 empty.
        std::uint16_t tagOf(const ThreadContext& context, std::uint32_t physical)
        {
            if (!valid(context, physical))
            {
                return 3;
            }
            switch (std::fpclassify(context.DoubleFPR[physical]))
            {
            case FP_ZERO:
                return 1;
            case FP_NORMAL:
                return 0;
            default:
                return 2;
            }
        }

        void writeEnvironment(const ThreadContext& context, std::uint8_t* memory)
        {
            std::memset(memory, 0, EnvironmentSize);
            const auto status = static_cast<std::uint16_t>(context.FPUStatus | (context.FPUTop << TopShift));
            std::uint16_t tags = 0;
            for (std::uint32_t i = 0; i < 8; i++)
            {
                tags = static_cast<std::uint16_t>(tags | (tagOf(context, i) << (i * 2)));
            }
            constexpr std::uint16_t Upper = 0xFFFF;
            const std::uint16_t words[] = { context.FPUControl, Upper, status, Upper, tags, Upper };
            std::memcpy(memory, words, sizeof(words));
        }

        void readEnvironment(ThreadContext& context, const std::uint8_t* memory)
        {
            std::uint16_t control;
            std::uint16_t status;
            std::uint16_t tags;
            std::memcpy(&control, memory, 2);
            std::memcpy(&status, memory + 4, 2);
            std::memcpy(&tags, memory + 8, 2);
            context.FPUControl = static_cast<std::uint16_t>((control & ControlKept) | ControlSet);
            context.FPUStatus = static_cast<std::uint16_t>(status & ConditionBits);
            context.FPUTop = (status >> TopShift) & 7;
            std::uint8_t held = 0;
            for (std::uint32_t i = 0; i < 8; i++)
            {
                held = static_cast<std::uint8_t>(held | (((tags >> (i * 2)) & 3) != 3 ? 1u << i : 0u));
            }
            context.FPUTags = held;
        }
    }

    double& st(ThreadContext& context, std::uint32_t i)
    {
        return context.DoubleFPR[(context.FPUTop + i) & 7];
    }

    void push(ThreadContext& context, double value)
    {
        context.FPUTop = (context.FPUTop - 1) & 7;
        context.FPUTags = static_cast<std::uint8_t>(context.FPUTags | 1u << context.FPUTop);
        st(context, 0) = value;
    }

    void pop(ThreadContext& context)
    {
        context.FPUTags = static_cast<std::uint8_t>(context.FPUTags & ~(1u << context.FPUTop));
        context.FPUTop = (context.FPUTop + 1) & 7;
    }

    double fromExtended(const std::uint8_t* memory)
    {
        std::uint64_t mantissa;
        std::uint16_t top;
        std::memcpy(&mantissa, memory, 8);
        std::memcpy(&top, memory + 8, 2);
        const bool negative = (top & 0x8000) != 0;
        const std::int32_t exponent = top & 0x7FFF;
        double value;
        if (exponent == 0x7FFF)
        {
            value = (mantissa << 1) == 0 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
        }
        else
        {
            // The integer bit is explicit: the mantissa is the value times 2^63.
            value = std::ldexp(static_cast<double>(mantissa), (exponent == 0 ? 1 : exponent) - 16383 - 63);
        }
        return negative ? -value : value;
    }

    void toExtended(double value, std::uint8_t* memory)
    {
        std::uint64_t mantissa = 0;
        std::uint16_t top = std::signbit(value) ? 0x8000 : 0;
        if (std::isnan(value))
        {
            const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
            mantissa = (std::uint64_t{ 1 } << 63) | ((bits & 0xFFFFFFFFFFFFFull) << 11);
            top |= 0x7FFF;
        }
        else if (std::isinf(value))
        {
            mantissa = std::uint64_t{ 1 } << 63;
            top |= 0x7FFF;
        }
        else if (value != 0)
        {
            int exponent = 0;
            const double fraction = std::frexp(std::fabs(value), &exponent);
            mantissa = static_cast<std::uint64_t>(std::ldexp(fraction, 64));
            top |= static_cast<std::uint16_t>(exponent - 1 + 16383);
        }
        std::memcpy(memory, &mantissa, 8);
        std::memcpy(memory + 8, &top, 2);
    }

    void sine(ThreadContext& context, std::uint8_t*)
    {
        st(context, 0) = std::sin(st(context, 0));
        setConditions(context, 0);
    }

    void cosine(ThreadContext& context, std::uint8_t*)
    {
        st(context, 0) = std::cos(st(context, 0));
        setConditions(context, 0);
    }

    void sineCosine(ThreadContext& context, std::uint8_t*)
    {
        const double angle = st(context, 0);
        st(context, 0) = std::sin(angle);
        push(context, std::cos(angle));
        setConditions(context, 0);
    }

    void tangent(ThreadContext& context, std::uint8_t*)
    {
        st(context, 0) = std::tan(st(context, 0));
        push(context, 1.0);
        setConditions(context, 0);
    }

    void arcTangent(ThreadContext& context, std::uint8_t*)
    {
        st(context, 1) = std::atan2(st(context, 1), st(context, 0));
        pop(context);
    }

    void logarithm(ThreadContext& context, std::uint8_t*)
    {
        st(context, 1) = st(context, 1) * std::log2(st(context, 0));
        pop(context);
    }

    void logarithmPlusOne(ThreadContext& context, std::uint8_t*)
    {
        st(context, 1) = st(context, 1) * std::log1p(st(context, 0)) / std::numbers::ln2;
        pop(context);
    }

    void exponentMinusOne(ThreadContext& context, std::uint8_t*)
    {
        st(context, 0) = std::exp2(st(context, 0)) - 1.0;
    }

    void scale(ThreadContext& context, std::uint8_t*)
    {
        const double by = std::trunc(st(context, 1));
        const int exponent = std::isnan(by) ? 0 : static_cast<int>(std::clamp(by, -100000.0, 100000.0));
        st(context, 0) = std::ldexp(st(context, 0), exponent);
    }

    void partialRemainder(ThreadContext& context, std::uint8_t*)
    {
        remainder(context, false);
    }

    void partialRemainderNearest(ThreadContext& context, std::uint8_t*)
    {
        remainder(context, true);
    }

    void examine(ThreadContext& context, std::uint8_t*)
    {
        // C3, C2 and C0: 001 NaN, 010 normal, 011 infinity, 100 zero, 110 denormal, 101
        // empty; C1 the sign.
        const double value = st(context, 0);
        std::uint16_t bits = std::signbit(value) ? C1 : 0;
        if (!valid(context, context.FPUTop))
        {
            setConditions(context, bits | C3 | C0);
            return;
        }
        switch (std::fpclassify(value))
        {
        case FP_NAN:
            bits |= C0;
            break;
        case FP_INFINITE:
            bits |= C2 | C0;
            break;
        case FP_ZERO:
            bits |= C3;
            break;
        case FP_SUBNORMAL:
            bits |= C3 | C2;
            break;
        default:
            bits |= C2;
            break;
        }
        setConditions(context, bits);
    }

    void loadExtended(ThreadContext& context, std::uint8_t* memory)
    {
        push(context, fromExtended(memory));
    }

    void storeExtended(ThreadContext& context, std::uint8_t* memory)
    {
        toExtended(st(context, 0), memory);
    }

    void storeExtendedPop(ThreadContext& context, std::uint8_t* memory)
    {
        toExtended(st(context, 0), memory);
        pop(context);
    }

    // FBLD and FBSTP: 18 packed BCD digits, the low ones first, and the sign in the tenth
    // byte's top bit.
    void loadDecimal(ThreadContext& context, std::uint8_t* memory)
    {
        double value = 0;
        for (std::int32_t i = 8; i >= 0; i--)
        {
            value = value * 100 + (memory[i] >> 4) * 10 + (memory[i] & 0xF);
        }
        push(context, (memory[9] & 0x80) != 0 ? -value : value);
    }

    void storeDecimalPop(ThreadContext& context, std::uint8_t* memory)
    {
        const double value = std::nearbyint(st(context, 0));
        auto magnitude = static_cast<std::uint64_t>(std::fabs(value));
        for (std::uint32_t i = 0; i < 9; i++)
        {
            const auto low = static_cast<std::uint8_t>(magnitude % 10);
            magnitude /= 10;
            const auto high = static_cast<std::uint8_t>(magnitude % 10);
            magnitude /= 10;
            memory[i] = static_cast<std::uint8_t>((high << 4) | low);
        }
        memory[9] = std::signbit(value) ? 0x80 : 0;
        pop(context);
    }

    void initialize(ThreadContext& context, std::uint8_t*)
    {
        context.FPUControl = InitialControl;
        context.FPUStatus = 0;
        context.FPUTop = 0;
        context.FPUTags = 0;
    }

    // FNSTENV also masks every exception, which they are here already.
    void storeEnvironment(ThreadContext& context, std::uint8_t* memory)
    {
        writeEnvironment(context, memory);
        context.FPUControl |= 0x3F;
    }

    void loadEnvironment(ThreadContext& context, std::uint8_t* memory)
    {
        readEnvironment(context, memory);
    }

    void save(ThreadContext& context, std::uint8_t* memory)
    {
        writeEnvironment(context, memory);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            toExtended(st(context, i), memory + EnvironmentSize + i * ExtendedSize);
        }
        initialize(context, memory);
    }

    void restore(ThreadContext& context, std::uint8_t* memory)
    {
        readEnvironment(context, memory);
        for (std::uint32_t i = 0; i < 8; i++)
        {
            st(context, i) = fromExtended(memory + EnvironmentSize + i * ExtendedSize);
        }
    }

    void roundExchange(ThreadContext& context, std::uint8_t*)
    {
        double value;
        std::memcpy(&value, context.Exchange, sizeof(value));
        switch ((context.FPUControl >> 10) & 3)
        {
        case 0: {
            // round() takes ties away from zero; to even, an odd one steps back.
            double whole = std::round(value);
            if (std::fabs(whole - value) == 0.5 && std::fmod(whole, 2.0) != 0.0)
            {
                whole -= std::copysign(1.0, value);
            }
            value = whole;
            break;
        }
        case 1:
            value = std::floor(value);
            break;
        case 2:
            value = std::ceil(value);
            break;
        default:
            value = std::trunc(value);
            break;
        }
        std::memcpy(context.Exchange, &value, sizeof(value));
    }

    std::uint32_t moveCondition(ZydisMnemonic mnemonic)
    {
        switch (mnemonic)
        {
        case ZYDIS_MNEMONIC_FCMOVB:
            return 0x2;
        case ZYDIS_MNEMONIC_FCMOVNB:
            return 0x3;
        case ZYDIS_MNEMONIC_FCMOVE:
            return 0x4;
        case ZYDIS_MNEMONIC_FCMOVNE:
            return 0x5;
        case ZYDIS_MNEMONIC_FCMOVBE:
            return 0x6;
        case ZYDIS_MNEMONIC_FCMOVNBE:
            return 0x7;
        case ZYDIS_MNEMONIC_FCMOVU:
            return 0xA;
        default:
            return 0xB;
        }
    }
}
