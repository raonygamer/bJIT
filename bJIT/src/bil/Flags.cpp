#include "bil/Flags.hpp"

#include <atomic>
#include <bit>

namespace bjit::bil
{
    namespace
    {
        std::atomic<UnspecifiedFlags> s_Unspecified = UnspecifiedFlags::Host;

        std::uint64_t maskOfWidth(unsigned width) noexcept
        {
            return width >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << width) - 1;
        }

        std::uint32_t bitIf(bool value, Flag flag) noexcept
        {
            return value ? bitOf(flag) : 0;
        }

        // ZF, SF and PF of an N-bit result.
        std::uint32_t resultFlags(std::uint64_t result, unsigned width) noexcept
        {
            const bool even = (std::popcount(static_cast<std::uint8_t>(result)) & 1) == 0;
            return bitIf(result == 0, Flag::ZF) | bitIf(((result >> (width - 1)) & 1) != 0, Flag::SF) | bitIf(even, Flag::PF);
        }

        std::uint64_t signExtended(std::uint64_t value, unsigned width) noexcept
        {
            const unsigned shift = 64 - width;
            return static_cast<std::uint64_t>(static_cast<std::int64_t>(value << shift) >> shift);
        }

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        // The flags the host's 32-bit instruction of kind leaves, of a and b, after
        // previous: only the flags a definition leaves unspecified are taken of them. The
        // stack pointer is moved past the red zone before PUSHFQ.
        std::uint32_t hostFlags(FlagsKind kind, std::uint32_t a, std::uint32_t b, std::uint32_t previous) noexcept
        {
            std::uint64_t flags = previous;
            std::uint32_t c = b;
            switch (kind)
            {
            case FlagsKind::Logic:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\ttest %[a], %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags) : [a] "r"(a) : "cc", "memory");
                break;
            case FlagsKind::ShiftLeft:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tshl %%cl, %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [a] "+r"(a) : "c"(c) : "cc", "memory");
                break;
            case FlagsKind::ShiftRight:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tshr %%cl, %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [a] "+r"(a) : "c"(c) : "cc", "memory");
                break;
            case FlagsKind::ShiftRightArithmetic:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tsar %%cl, %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [a] "+r"(a) : "c"(c) : "cc", "memory");
                break;
            case FlagsKind::RotateLeft:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\trol %%cl, %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [a] "+r"(a) : "c"(c) : "cc", "memory");
                break;
            case FlagsKind::RotateRight:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tror %%cl, %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [a] "+r"(a) : "c"(c) : "cc", "memory");
                break;
            case FlagsKind::MultiplyUnsigned: {
                std::uint32_t high = 0;
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tmull %[b]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), "+a"(a), "=d"(high) : [b] "r"(b) : "cc", "memory");
                break;
            }
            case FlagsKind::MultiplySigned:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\timul %[b], %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [a] "+r"(a) : [b] "r"(b) : "cc", "memory");
                break;
            case FlagsKind::BitScan: {
                std::uint32_t index = 0;
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tbsf %[a], %[i]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags), [i] "+r"(index) : [a] "r"(a) : "cc", "memory");
                break;
            }
            case FlagsKind::BitTest:
                asm volatile("lea -128(%%rsp), %%rsp\n\tpush %[f]\n\tpopfq\n\tbt %[b], %[a]\n\tpushfq\n\tpop %[f]\n\tlea 128(%%rsp), %%rsp" : [f] "+r"(flags) : [a] "r"(a), [b] "r"(b) : "cc", "memory");
                break;
            default:
                break;
            }
            return static_cast<std::uint32_t>(flags) & StatusMask;
        }
#else
        std::uint32_t hostFlags(FlagsKind, std::uint32_t, std::uint32_t, std::uint32_t) noexcept
        {
            return 0;
        }
#endif

        // The flags the definition computes, which bits those are, and which of them it
        // takes from the flags before.
        struct Computed
        {
            std::uint32_t Flags = 0;
            std::uint32_t Defined = StatusMask;
            std::uint32_t Preserved = 0;
        };

        Computed compute(FlagsKind kind, unsigned width, std::uint64_t a, std::uint64_t b, std::uint32_t previous) noexcept
        {
            const std::uint64_t mask = maskOfWidth(width);
            const unsigned top = width - 1;
            a &= mask;
            b &= mask;
            const bool carryIn = (previous & bitOf(Flag::CF)) != 0;
            const auto adding = [&](std::uint64_t right, bool carry)
            {
                const std::uint64_t full = a + right + (carry ? 1 : 0);
                const std::uint64_t result = full & mask;
                return bitIf((full >> width) != 0, Flag::CF) | bitIf((((a ^ result) & (right ^ result)) >> top & 1) != 0, Flag::OF) | bitIf(((a ^ right ^ result) >> 4 & 1) != 0, Flag::AF) | resultFlags(result, width);
            };
            const auto subtracting = [&](std::uint64_t left, std::uint64_t right, bool borrow)
            {
                const std::uint64_t result = (left - right - (borrow ? 1 : 0)) & mask;
                const bool borrows = left < right + (borrow ? 1 : 0);
                return bitIf(borrows, Flag::CF) | bitIf((((left ^ right) & (left ^ result)) >> top & 1) != 0, Flag::OF) | bitIf(((left ^ right ^ result) >> 4 & 1) != 0, Flag::AF) | resultFlags(result, width);
            };
            const std::uint32_t carry = previous & bitOf(Flag::CF);
            switch (kind)
            {
            case FlagsKind::Add:
                return { adding(b, false) };
            case FlagsKind::Sub:
                return { subtracting(a, b, false) };
            case FlagsKind::AddWithCarry:
                return { adding(b, carryIn) };
            case FlagsKind::SubWithBorrow:
                return { subtracting(a, b, carryIn) };
            case FlagsKind::Increment:
                return { (adding(1, false) & ~bitOf(Flag::CF)) | carry, StatusMask, bitOf(Flag::CF) };
            case FlagsKind::Decrement:
                return { (subtracting(a, 1, false) & ~bitOf(Flag::CF)) | carry, StatusMask, bitOf(Flag::CF) };
            case FlagsKind::Negate:
                return { subtracting(0, a, false) };
            case FlagsKind::Logic:
                return { resultFlags(a, width), StatusMask & ~bitOf(Flag::AF) };
            case FlagsKind::ShiftLeft:
            case FlagsKind::ShiftRight:
            case FlagsKind::ShiftRightArithmetic: {
                const unsigned count = static_cast<unsigned>(b & 31);
                if (count == 0)
                {
                    return { previous, StatusMask, StatusMask };
                }
                std::uint64_t result = 0;
                bool out = false;
                bool overflow = false;
                bool carryDefined = true;
                if (kind == FlagsKind::ShiftLeft)
                {
                    result = count >= 64 ? 0 : (a << count) & mask;
                    carryDefined = count < width;
                    out = carryDefined && ((a >> (width - count)) & 1) != 0;
                    overflow = out != (((result >> top) & 1) != 0);
                }
                else if (kind == FlagsKind::ShiftRight)
                {
                    result = count >= width ? 0 : a >> count;
                    carryDefined = count < width;
                    out = carryDefined && ((a >> (count - 1)) & 1) != 0;
                    overflow = ((a >> top) & 1) != 0;
                }
                else
                {
                    const std::uint64_t signedValue = signExtended(a, width);
                    const unsigned shift = count >= width ? width - 1 : count;
                    result = static_cast<std::uint64_t>(static_cast<std::int64_t>(signedValue) >> shift) & mask;
                    out = ((static_cast<std::int64_t>(signedValue) >> (count >= width ? width - 1 : count - 1)) & 1) != 0;
                }
                std::uint32_t defined = StatusMask & ~bitOf(Flag::AF);
                if (count != 1)
                {
                    defined &= ~bitOf(Flag::OF);
                }
                if (!carryDefined)
                {
                    defined &= ~bitOf(Flag::CF);
                }
                return { bitIf(out, Flag::CF) | bitIf(overflow, Flag::OF) | resultFlags(result, width), defined };
            }
            case FlagsKind::RotateLeft:
            case FlagsKind::RotateRight: {
                const unsigned count = static_cast<unsigned>(b & 31);
                if (count == 0)
                {
                    return { previous, StatusMask, StatusMask };
                }
                const unsigned rotation = count % width;
                const std::uint64_t result = rotation == 0 ? a : kind == FlagsKind::RotateLeft ? ((a << rotation) | (a >> (width - rotation))) & mask
                                                                                               : ((a >> rotation) | (a << (width - rotation))) & mask;
                const bool high = ((result >> top) & 1) != 0;
                const bool out = kind == FlagsKind::RotateLeft ? (result & 1) != 0 : high;
                const bool overflow = kind == FlagsKind::RotateLeft ? out != high : high != (((result >> (top - 1)) & 1) != 0);
                const std::uint32_t kept = previous & (bitOf(Flag::PF) | bitOf(Flag::AF) | bitOf(Flag::ZF) | bitOf(Flag::SF));
                const std::uint32_t defined = count == 1 ? StatusMask : StatusMask & ~bitOf(Flag::OF);
                return { kept | bitIf(out, Flag::CF) | bitIf(overflow, Flag::OF), defined, bitOf(Flag::PF) | bitOf(Flag::AF) | bitOf(Flag::ZF) | bitOf(Flag::SF) };
            }
            case FlagsKind::MultiplyUnsigned: {
                const bool wide = ((a * b) >> width) != 0;
                return { bitIf(wide, Flag::CF) | bitIf(wide, Flag::OF), bitOf(Flag::CF) | bitOf(Flag::OF) };
            }
            case FlagsKind::MultiplySigned: {
                const auto product = static_cast<std::int64_t>(signExtended(a, width)) * static_cast<std::int64_t>(signExtended(b, width));
                const bool wide = static_cast<std::uint64_t>(product) != signExtended(static_cast<std::uint64_t>(product) & mask, width);
                return { bitIf(wide, Flag::CF) | bitIf(wide, Flag::OF), bitOf(Flag::CF) | bitOf(Flag::OF) };
            }
            case FlagsKind::BitScan:
                return { bitIf(a == 0, Flag::ZF), bitOf(Flag::ZF) };
            case FlagsKind::BitTest:
                return { bitIf(((a >> (b % width)) & 1) != 0, Flag::CF) | (previous & bitOf(Flag::ZF)), bitOf(Flag::CF) | bitOf(Flag::ZF), bitOf(Flag::ZF) };
            case FlagsKind::FloatCompare: {
                const auto compared = [](auto left, auto right)
                {
                    const bool unordered = left != left || right != right;
                    return bitIf(unordered || left == right, Flag::ZF) | bitIf(unordered, Flag::PF) | bitIf(unordered || left < right, Flag::CF);
                };
                if (width == 32)
                {
                    return { compared(std::bit_cast<float>(static_cast<std::uint32_t>(a)), std::bit_cast<float>(static_cast<std::uint32_t>(b))) };
                }
                return { compared(std::bit_cast<double>(a), std::bit_cast<double>(b)) };
            }
            default:
                return {};
            }
        }
    }

    FlagsValue flagsOf(FlagsKind kind, Type width, std::uint64_t a, std::uint64_t b, FlagsValue previous) noexcept
    {
        const Computed computed = compute(kind, bitWidth(width), a, b, previous.Flags);
        std::uint32_t undefined = (StatusMask & ~computed.Defined) | (previous.Undefined & computed.Preserved);
        // ADC and SBB compute every flag from CF.
        if ((kind == FlagsKind::AddWithCarry || kind == FlagsKind::SubWithBorrow) && (previous.Undefined & bitOf(Flag::CF)) != 0)
        {
            undefined = StatusMask;
        }
        if (computed.Defined == StatusMask || s_Unspecified.load(std::memory_order_relaxed) == UnspecifiedFlags::Clear)
        {
            return { computed.Flags & computed.Defined, undefined };
        }
        const std::uint32_t unspecified = hostFlags(kind, static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b), previous.Flags) & ~computed.Defined;
        return { (computed.Flags & computed.Defined) | unspecified, undefined };
    }

    void setUnspecifiedFlags(UnspecifiedFlags unspecified) noexcept
    {
        s_Unspecified.store(unspecified, std::memory_order_relaxed);
    }

    std::uint32_t flagsOf(FlagsKind kind, Type width, std::uint64_t a, std::uint64_t b, std::uint32_t previous) noexcept
    {
        return flagsOf(kind, width, a, b, FlagsValue{ previous, 0 }).Flags;
    }
}
