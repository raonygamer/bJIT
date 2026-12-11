#include "bil/Interpreter.hpp"

#include "bil/HandlerTable.hpp"
#include "bil/Verifier.hpp"

#include <bjit/Memory.hpp>

#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <type_traits>

namespace bjit::bil
{
    using namespace handlers;

    namespace
    {
        std::uint64_t multiplyHigh64(std::uint64_t left, std::uint64_t right) noexcept
        {
            const std::uint64_t leftLow = left & 0xFFFFFFFF;
            const std::uint64_t leftHigh = left >> 32;
            const std::uint64_t rightLow = right & 0xFFFFFFFF;
            const std::uint64_t rightHigh = right >> 32;
            const std::uint64_t low = leftLow * rightLow;
            const std::uint64_t middle1 = leftLow * rightHigh;
            const std::uint64_t middle2 = leftHigh * rightLow;
            const std::uint64_t carry = ((low >> 32) + (middle1 & 0xFFFFFFFF) + (middle2 & 0xFFFFFFFF)) >> 32;
            return leftHigh * rightHigh + (middle1 >> 32) + (middle2 >> 32) + carry;
        }

        // The operations, each as apply over an unsigned type, or bool for i1.

        struct Add
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                return static_cast<U>(Promoted<U>(left) + Promoted<U>(right));
            }
        };

        struct Sub
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                return static_cast<U>(Promoted<U>(left) - Promoted<U>(right));
            }
        };

        struct Mul
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                return static_cast<U>(Promoted<U>(left) * Promoted<U>(right));
            }
        };

        struct MulHighUnsigned
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                if constexpr (sizeof(U) < 8)
                {
                    return static_cast<U>((std::uint64_t{ left } * right) >> WidthOf<U>);
                }
                else
                {
                    return multiplyHigh64(left, right);
                }
            }
        };

        struct MulHighSigned
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                using S = std::make_signed_t<U>;
                if constexpr (sizeof(U) < 8)
                {
                    const std::int64_t product = std::int64_t{ static_cast<S>(left) } * static_cast<S>(right);
                    return static_cast<U>(static_cast<std::uint64_t>(product) >> WidthOf<U>);
                }
                else
                {
                    // The unsigned high half, less what reading a negative operand as
                    // unsigned added: the other operand, shifted out of the low half.
                    U high = multiplyHigh64(left, right);
                    high -= topBit(left) ? right : 0;
                    high -= topBit(right) ? left : 0;
                    return high;
                }
            }
        };

        struct And
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                return static_cast<U>(left & right);
            }
        };

        struct Or
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                return static_cast<U>(left | right);
            }
        };

        struct Xor
        {
            template <typename U>
            static U apply(U left, U right) noexcept
            {
                return static_cast<U>(left ^ right);
            }
        };

        template <typename U>
        unsigned countOf(U count) noexcept
        {
            return static_cast<unsigned>(count) & (WidthOf<U> - 1);
        }

        struct ShiftLeft
        {
            template <typename U>
            static U apply(U value, U count) noexcept
            {
                return static_cast<U>(Promoted<U>(value) << countOf(count));
            }
        };

        struct ShiftRight
        {
            template <typename U>
            static U apply(U value, U count) noexcept
            {
                return static_cast<U>(value >> countOf(count));
            }
        };

        struct ShiftRightArithmetic
        {
            template <typename U>
            static U apply(U value, U count) noexcept
            {
                return static_cast<U>(static_cast<std::make_signed_t<U>>(value) >> countOf(count));
            }
        };

        struct RotateLeft
        {
            template <typename U>
            static U apply(U value, U count) noexcept
            {
                return std::rotl(value, static_cast<int>(countOf(count)));
            }
        };

        struct RotateRight
        {
            template <typename U>
            static U apply(U value, U count) noexcept
            {
                return std::rotr(value, static_cast<int>(countOf(count)));
            }
        };

        struct Neg
        {
            template <typename U>
            static U apply(U value) noexcept
            {
                return static_cast<U>(Promoted<U>(0) - Promoted<U>(value));
            }
        };

        struct Not
        {
            template <typename U>
            static U apply(U value) noexcept
            {
                if constexpr (std::is_same_v<U, bool>)
                {
                    return !value;
                }
                else
                {
                    return static_cast<U>(~Promoted<U>(value));
                }
            }
        };

        struct PopCount
        {
            template <typename U>
            static U apply(U value) noexcept
            {
                return static_cast<U>(std::popcount(value));
            }
        };

        struct LeadingZeros
        {
            template <typename U>
            static U apply(U value) noexcept
            {
                return static_cast<U>(std::countl_zero(value));
            }
        };

        struct TrailingZeros
        {
            template <typename U>
            static U apply(U value) noexcept
            {
                return static_cast<U>(std::countr_zero(value));
            }
        };

        struct ByteSwap
        {
            template <typename U>
            static U apply(U value) noexcept
            {
                return std::byteswap(value);
            }
        };

        struct Equal
        {
            template <typename U>
            static bool apply(U left, U right) noexcept
            {
                return left == right;
            }
        };

        struct NotEqual
        {
            template <typename U>
            static bool apply(U left, U right) noexcept
            {
                return left != right;
            }
        };

        struct LessUnsigned
        {
            template <typename U>
            static bool apply(U left, U right) noexcept
            {
                return left < right;
            }
        };

        struct LessEqualUnsigned
        {
            template <typename U>
            static bool apply(U left, U right) noexcept
            {
                return left <= right;
            }
        };

        struct LessSigned
        {
            template <typename U>
            static bool apply(U left, U right) noexcept
            {
                using S = std::make_signed_t<U>;
                return static_cast<S>(left) < static_cast<S>(right);
            }
        };

        struct LessEqualSigned
        {
            template <typename U>
            static bool apply(U left, U right) noexcept
            {
                using S = std::make_signed_t<U>;
                return static_cast<S>(left) <= static_cast<S>(right);
            }
        };

        struct AddCarry
        {
            template <typename U>
            static bool apply(U left, U right, bool carry) noexcept
            {
                const U sum = Add::apply(left, right);
                const U total = Add::apply<U>(sum, carry);
                return sum < left || total < sum;
            }
        };

        struct AddOverflow
        {
            template <typename U>
            static bool apply(U left, U right, bool carry) noexcept
            {
                const U total = Add::apply<U>(Add::apply(left, right), carry);
                return topBit(static_cast<U>((left ^ total) & (right ^ total)));
            }
        };

        struct SubBorrow
        {
            template <typename U>
            static bool apply(U left, U right, bool borrow) noexcept
            {
                return left < right || (borrow && left == right);
            }
        };

        struct SubOverflow
        {
            template <typename U>
            static bool apply(U left, U right, bool borrow) noexcept
            {
                const U total = Sub::apply<U>(Sub::apply(left, right), borrow);
                return topBit(static_cast<U>((left ^ right) & (left ^ total)));
            }
        };

        // The forms the operations run in, each a handler per type.

        template <typename Operation>
        struct Unary
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                put<U>(frame, instruction->Result, Operation::template apply<U>(get<U>(frame, instruction->Operands[0])));
                return instruction + 1;
            }
        };

        template <typename Operation>
        struct Binary
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const U left = get<U>(frame, instruction->Operands[0]);
                const U right = get<U>(frame, instruction->Operands[1]);
                put<U>(frame, instruction->Result, Operation::template apply<U>(left, right));
                return instruction + 1;
            }
        };

        template <typename Operation>
        struct Compare
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const U left = get<U>(frame, instruction->Operands[0]);
                const U right = get<U>(frame, instruction->Operands[1]);
                put<bool>(frame, instruction->Result, Operation::template apply<U>(left, right));
                return instruction + 1;
            }
        };

        template <typename Operation>
        struct Flag
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const U left = get<U>(frame, instruction->Operands[0]);
                const U right = get<U>(frame, instruction->Operands[1]);
                const bool carry = get<bool>(frame, instruction->Operands[2]);
                put<bool>(frame, instruction->Result, Operation::template apply<U>(left, right, carry));
                return instruction + 1;
            }
        };

        template <bool Signed, bool Remainder>
        struct Divide
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const U left = get<U>(frame, instruction->Operands[0]);
                const U right = get<U>(frame, instruction->Operands[1]);
                if (right == 0)
                {
                    return stopAt(instruction, frame, StopReason::Fault, FaultKind::Arithmetic);
                }
                U result;
                if constexpr (Signed)
                {
                    using S = std::make_signed_t<U>;
                    const S dividend = static_cast<S>(left);
                    const S divisor = static_cast<S>(right);
                    if (dividend == std::numeric_limits<S>::min() && divisor == -1)
                    {
                        return stopAt(instruction, frame, StopReason::Fault, FaultKind::Arithmetic);
                    }
                    result = static_cast<U>(Remainder ? dividend % divisor : dividend / divisor);
                }
                else
                {
                    result = static_cast<U>(Remainder ? left % right : left / right);
                }
                put<U>(frame, instruction->Result, result);
                return instruction + 1;
            }
        };

        // Into the result's type: Auxiliary is 64 less the operand's width.
        struct SignExtend
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const unsigned shift = instruction->Auxiliary;
                const std::int64_t value = static_cast<std::int64_t>(frame.Values[instruction->Operands[0]].Low << shift) >> shift;
                put<U>(frame, instruction->Result, static_cast<U>(value));
                return instruction + 1;
            }
        };

        template <Ordering Order>
        struct Load
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const Address address = get<Address>(frame, instruction->Operands[0]);
                if (frame.Journal)
                {
                    frame.Journal->noteLoad(address, sizeof(U));
                }
                const U value = bjit::load<U>(address);
                // Guest memory is shared with other threads' translated code, which no C++
                // atomics describe: the fences give the host's ordering instructions, as
                // translated code orders its accesses.
                if constexpr (Order == Ordering::Shared)
                {
                    std::atomic_thread_fence(std::memory_order_acquire);
                }
                else if constexpr (Order == Ordering::Device)
                {
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                }
                put<U>(frame, instruction->Result, value);
                return instruction + 1;
            }
        };

        template <Ordering Order>
        struct Store
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                if constexpr (Order == Ordering::Shared)
                {
                    std::atomic_thread_fence(std::memory_order_release);
                }
                else if constexpr (Order == Ordering::Device)
                {
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                }
                const Address address = get<Address>(frame, instruction->Operands[0]);
                if (frame.Journal)
                {
                    frame.Journal->noteStore(address, sizeof(U));
                }
                bjit::store<U>(address, get<U>(frame, instruction->Operands[1]));
                if (frame.Journal)
                {
                    frame.Journal->stored();
                }
                return instruction + 1;
            }
        };

        // v128 loads and stores, ordered as Load and Store order theirs.
        template <Ordering Order>
        struct LoadVector
        {
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const Address address = get<Address>(frame, instruction->Operands[0]);
                if (frame.Journal)
                {
                    frame.Journal->noteLoad(address, sizeof(Cell));
                }
                Cell cell;
                std::memcpy(static_cast<void*>(&cell), toPointer<const void>(address), sizeof(Cell));
                if constexpr (Order == Ordering::Shared)
                {
                    std::atomic_thread_fence(std::memory_order_acquire);
                }
                else if constexpr (Order == Ordering::Device)
                {
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                }
                frame.Values[instruction->Result] = cell;
                return instruction + 1;
            }
        };

        template <Ordering Order>
        struct StoreVector
        {
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                if constexpr (Order == Ordering::Shared)
                {
                    std::atomic_thread_fence(std::memory_order_release);
                }
                else if constexpr (Order == Ordering::Device)
                {
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                }
                const Address address = get<Address>(frame, instruction->Operands[0]);
                if (frame.Journal)
                {
                    frame.Journal->noteStore(address, sizeof(Cell));
                }
                std::memcpy(toPointer<void>(address), &frame.Values[instruction->Operands[1]], sizeof(Cell));
                GuestWrites::note(address, sizeof(Cell));
                if (frame.Journal)
                {
                    frame.Journal->stored();
                }
                return instruction + 1;
            }
        };

        // A run of accesses is ordered as one access of its ordering: as a store before it,
        // and as a load after it.
        void orderBefore(Ordering order) noexcept
        {
            if (order == Ordering::Shared)
            {
                std::atomic_thread_fence(std::memory_order_release);
            }
            else if (order == Ordering::Device)
            {
                std::atomic_thread_fence(std::memory_order_seq_cst);
            }
        }

        void orderAfter(Ordering order) noexcept
        {
            if (order == Ordering::Shared)
            {
                std::atomic_thread_fence(std::memory_order_acquire);
            }
            else if (order == Ordering::Device)
            {
                std::atomic_thread_fence(std::memory_order_seq_cst);
            }
        }

        // The elements of a CopyMemory or FillMemory: their count, signed for their
        // direction, and their bytes from the lowest, where they lie in one run below 4 GB.
        template <typename U>
        struct ElementRun
        {
            std::uint64_t Count = 0;
            std::uint32_t Step = 0;
            std::uint64_t Low = 0;
            bool Whole = false;

            ElementRun(Address first, std::int64_t count) noexcept
                :
                Count(count < 0 ? 0 - static_cast<std::uint64_t>(count) : static_cast<std::uint64_t>(count)),
                Step(count < 0 ? 0 - static_cast<std::uint32_t>(sizeof(U)) : static_cast<std::uint32_t>(sizeof(U)))
            {
                const std::uint64_t below = count < 0 ? (Count - 1) * sizeof(U) : 0;
                Whole = Count <= (std::uint64_t{ 1 } << 32) && below <= first && first - below + Count * sizeof(U) <= (std::uint64_t{ 1 } << 32);
                Low = first - below;
            }

            std::uint64_t bytes() const noexcept
            {
                return Count * sizeof(U);
            }
        };

        // Notes a run's pages written, which may be all 4 GB of them.
        void noteRun(std::uint64_t low, std::uint64_t bytes) noexcept
        {
            if (bytes <= std::numeric_limits<std::uint32_t>::max())
            {
                GuestWrites::note(static_cast<Address>(low), static_cast<std::uint32_t>(bytes));
                return;
            }
            const auto half = static_cast<std::uint32_t>(bytes / 2);
            GuestWrites::note(static_cast<Address>(low), half);
            GuestWrites::note(static_cast<Address>(low + half), static_cast<std::uint32_t>(bytes - half));
        }

        // Element by element, where elements overlap those written before them or the run
        // wraps, and where a journal notes each.
        struct MemoryCopy
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const auto order = orderingOf(instruction->Auxiliary);
                Address destination = get<Address>(frame, instruction->Operands[0]);
                Address source = get<Address>(frame, instruction->Operands[1]);
                const auto count = static_cast<std::int64_t>(frame.Values[instruction->Operands[2]].Low);
                const ElementRun<U> to(destination, count);
                const ElementRun<U> from(source, count);
                if (to.Count == 0)
                {
                    return instruction + 1;
                }
                orderBefore(order);
                // An element reads what an earlier one wrote where the destination is ahead
                // of the source in the copy's direction, by less than the run.
                const std::uint32_t ahead = count < 0 ? source - destination : destination - source;
                const bool rereads = ahead != 0 && ahead < to.bytes();
                if (frame.Journal == nullptr && to.Whole && from.Whole && !rereads)
                {
                    std::memmove(toPointer<void>(static_cast<Address>(to.Low)), toPointer<const void>(static_cast<Address>(from.Low)), to.bytes());
                    noteRun(to.Low, to.bytes());
                }
                else
                {
                    for (std::uint64_t i = 0; i < to.Count; i++)
                    {
                        if (frame.Journal)
                        {
                            frame.Journal->noteLoad(source, sizeof(U));
                            frame.Journal->noteStore(destination, sizeof(U));
                        }
                        bjit::store<U>(destination, bjit::load<U>(source));
                        if (frame.Journal)
                        {
                            frame.Journal->stored();
                        }
                        destination += to.Step;
                        source += to.Step;
                    }
                }
                orderAfter(order);
                return instruction + 1;
            }
        };

        struct MemoryFill
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const auto order = orderingOf(instruction->Auxiliary);
                Address destination = get<Address>(frame, instruction->Operands[0]);
                const U value = get<U>(frame, instruction->Operands[1]);
                const auto count = static_cast<std::int64_t>(frame.Values[instruction->Operands[2]].Low);
                const ElementRun<U> to(destination, count);
                if (to.Count == 0)
                {
                    return instruction + 1;
                }
                orderBefore(order);
                if (frame.Journal == nullptr && to.Whole)
                {
                    auto* const first = toPointer<std::byte>(static_cast<Address>(to.Low));
                    if constexpr (sizeof(U) == 1)
                    {
                        std::memset(first, static_cast<int>(value), to.bytes());
                    }
                    else
                    {
                        for (std::uint64_t i = 0; i < to.Count; i++)
                        {
                            std::memcpy(first + i * sizeof(U), &value, sizeof(U));
                        }
                    }
                    noteRun(to.Low, to.bytes());
                }
                else
                {
                    for (std::uint64_t i = 0; i < to.Count; i++)
                    {
                        if (frame.Journal)
                        {
                            frame.Journal->noteStore(destination, sizeof(U));
                        }
                        bjit::store<U>(destination, value);
                        if (frame.Journal)
                        {
                            frame.Journal->stored();
                        }
                        destination += to.Step;
                    }
                }
                orderAfter(order);
                return instruction + 1;
            }
        };

        // Serializes the locked accesses that straddle their type's alignment, which host
        // atomics cannot make. They are indivisible to each other, not to translated code;
        // guests do not lock unaligned memory.
        std::mutex s_UnalignedAtomics;

        template <typename U>
        bool alignedForAtomics(const U* pointer) noexcept
        {
            return reinterpret_cast<std::uintptr_t>(pointer) % std::atomic_ref<U>::required_alignment == 0;
        }

        template <AtomicOperation Operation>
        struct Atomic
        {
            template <typename U>
            static U combine(U old, U value) noexcept
            {
                if constexpr (Operation == AtomicOperation::Add)
                {
                    return Add::apply(old, value);
                }
                else if constexpr (Operation == AtomicOperation::And)
                {
                    return static_cast<U>(old & value);
                }
                else if constexpr (Operation == AtomicOperation::Or)
                {
                    return static_cast<U>(old | value);
                }
                else if constexpr (Operation == AtomicOperation::Xor)
                {
                    return static_cast<U>(old ^ value);
                }
                else
                {
                    return value;
                }
            }

            template <typename U>
            static U apply(std::atomic_ref<U> memory, U value) noexcept
            {
                constexpr auto order = std::memory_order_seq_cst;
                if constexpr (Operation == AtomicOperation::Add)
                {
                    return memory.fetch_add(value, order);
                }
                else if constexpr (Operation == AtomicOperation::And)
                {
                    return memory.fetch_and(value, order);
                }
                else if constexpr (Operation == AtomicOperation::Or)
                {
                    return memory.fetch_or(value, order);
                }
                else if constexpr (Operation == AtomicOperation::Xor)
                {
                    return memory.fetch_xor(value, order);
                }
                else
                {
                    return memory.exchange(value, order);
                }
            }

            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const Address address = get<Address>(frame, instruction->Operands[0]);
                const U value = get<U>(frame, instruction->Operands[1]);
                if (frame.Journal)
                {
                    frame.Journal->noteStore(address, sizeof(U));
                }
                U* pointer = toPointer<U>(address);
                U old;
                if (alignedForAtomics(pointer))
                {
                    old = apply<U>(std::atomic_ref<U>(*pointer), value);
                }
                else
                {
                    const std::scoped_lock lock(s_UnalignedAtomics);
                    old = bjit::load<U>(address);
                    const U result = combine<U>(old, value);
                    std::memcpy(pointer, &result, sizeof(U));
                }
                GuestWrites::note(address, sizeof(U));
                if (frame.Journal)
                {
                    frame.Journal->stored();
                }
                put<U>(frame, instruction->Result, old);
                return instruction + 1;
            }
        };

        struct CompareExchange
        {
            template <typename U>
            static const Instruction* run(const Instruction* instruction, Frame& frame) noexcept
            {
                const Address address = get<Address>(frame, instruction->Operands[0]);
                U expected = get<U>(frame, instruction->Operands[1]);
                const U desired = get<U>(frame, instruction->Operands[2]);
                if (frame.Journal)
                {
                    frame.Journal->noteStore(address, sizeof(U));
                }
                U* pointer = toPointer<U>(address);
                if (alignedForAtomics(pointer))
                {
                    std::atomic_ref<U>(*pointer).compare_exchange_strong(expected, desired, std::memory_order_seq_cst);
                }
                else
                {
                    const std::scoped_lock lock(s_UnalignedAtomics);
                    const U old = bjit::load<U>(address);
                    if (old == expected)
                    {
                        std::memcpy(pointer, &desired, sizeof(U));
                    }
                    expected = old;
                }
                // An i386 writes the destination either way.
                GuestWrites::note(address, sizeof(U));
                if (frame.Journal)
                {
                    frame.Journal->stored();
                }
                put<U>(frame, instruction->Result, expected);
                return instruction + 1;
            }
        };

        // The bytes of an f80: its significand's, then its sign and exponent's.
        constexpr std::size_t SignificandSize = sizeof(std::uint64_t);
        constexpr std::size_t Float80Size = SignificandSize + sizeof(std::uint16_t);

        // Size bytes between a cell and a home. An f80's two parts are each copied whole,
        // as the host's x87 reads and writes one: a copy that took bytes of both at once
        // would wait for both of the x87's stores.
        template <std::size_t Size>
        Cell fromHome(const std::byte* home) noexcept
        {
            Cell cell;
            if constexpr (Size == Float80Size)
            {
                std::uint16_t top = 0;
                std::memcpy(&cell.Low, home, SignificandSize);
                std::memcpy(&top, home + SignificandSize, sizeof(top));
                cell.High = top;
            }
            else
            {
                std::memcpy(static_cast<void*>(&cell), home, Size);
            }
            return cell;
        }

        template <std::size_t Size>
        void toHome(std::byte* home, const Cell& cell) noexcept
        {
            if constexpr (Size == Float80Size)
            {
                const auto top = static_cast<std::uint16_t>(cell.High);
                std::memcpy(home, &cell.Low, SignificandSize);
                std::memcpy(home + SignificandSize, &top, sizeof(top));
            }
            else
            {
                std::memcpy(home, &cell, Size);
            }
        }

        // Guest state at its home: Immediate is its offset in the state.
        template <std::size_t Size>
        const Instruction* getState(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = fromHome<Size>(frame.State + instruction->Immediate);
            return instruction + 1;
        }

        template <std::size_t Size>
        const Instruction* setState(const Instruction* instruction, Frame& frame) noexcept
        {
            toHome<Size>(frame.State + instruction->Immediate, frame.Values[instruction->Operands[0]]);
            return instruction + 1;
        }

        // An i1 slot: bit Auxiliary of the byte at Immediate.
        const Instruction* getStateBit(const Instruction* instruction, Frame& frame) noexcept
        {
            const auto byte = std::to_integer<unsigned>(frame.State[instruction->Immediate]);
            put<bool>(frame, instruction->Result, ((byte >> instruction->Auxiliary) & 1) != 0);
            return instruction + 1;
        }

        const Instruction* setStateBit(const Instruction* instruction, Frame& frame) noexcept
        {
            std::byte& byte = frame.State[instruction->Immediate];
            const auto bit = std::byte{ 1 } << instruction->Auxiliary;
            byte = get<bool>(frame, instruction->Operands[0]) ? (byte | bit) : (byte & ~bit);
            return instruction + 1;
        }

        // A flags slot: the status bits of the 32 bits at Immediate, as EFLAGS has them; a
        // store keeps the other bits there.
        const Instruction* getStateFlags(const Instruction* instruction, Frame& frame) noexcept
        {
            std::uint32_t bits = 0;
            std::memcpy(&bits, frame.State + instruction->Immediate, sizeof(bits));
            frame.Values[instruction->Result] = { bits & StatusMask, frame.StatusUndefined };
            return instruction + 1;
        }

        const Instruction* setStateFlags(const Instruction* instruction, Frame& frame) noexcept
        {
            std::uint32_t bits = 0;
            std::memcpy(&bits, frame.State + instruction->Immediate, sizeof(bits));
            bits = (bits & ~StatusMask) | (get<std::uint32_t>(frame, instruction->Operands[0]) & StatusMask);
            std::memcpy(frame.State + instruction->Immediate, &bits, sizeof(bits));
            frame.StatusUndefined = frame.Values[instruction->Operands[0]].High;
            return instruction + 1;
        }

        // unspecified.flags: every status flag undefined, left so by its instruction, and
        // clear.
        const Instruction* unspecifiedFlags(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { 0, (std::uint64_t{ instruction->Source } << 32) | StatusMask };
            return instruction + 1;
        }

        // flagsof: Auxiliary its kind and width, as bil/Flags.hpp packs them.
        const Instruction* flagsOfHandler(const Instruction* instruction, Frame& frame) noexcept
        {
            const FlagsKind kind = kindOf(instruction->Auxiliary);
            const FlagsDefinition& definition = definitionOf(kind);
            const std::uint64_t a = frame.Values[instruction->Operands[0]].Low;
            const std::uint64_t b = definition.DataOperands > 1 ? frame.Values[instruction->Operands[1]].Low : 0;
            Cell previous{};
            if (definition.TakesFlags)
            {
                previous = frame.Values[instruction->Operands[definition.DataOperands]];
            }
            const FlagsValue flags = flagsOf(kind, widthOf(instruction->Auxiliary), a, b, FlagsValue{ static_cast<std::uint32_t>(previous.Low), static_cast<std::uint32_t>(previous.High) });
            // Left so by this operation where it leaves undefined bits that were not already.
            const std::uint64_t leftBy = (flags.Undefined & ~static_cast<std::uint32_t>(previous.High)) != 0 ? std::uint64_t{ instruction->Source } : previous.High >> 32;
            frame.Values[instruction->Result] = { flags.Flags, flags.Undefined != 0 ? (leftBy << 32) | flags.Undefined : 0 };
            return instruction + 1;
        }

        // Notes the block's first read of read, of the flags value, where any is undefined and
        // the frame keeps a note: a lowered block's does not, nor are its flags tracked.
        void noteRead(const Instruction* instruction, Frame& frame, const Cell& flags, std::uint32_t read) noexcept
        {
            const std::uint32_t undefined = static_cast<std::uint32_t>(flags.High) & read;
            if (undefined != 0 && frame.Unspecified != nullptr && frame.Unspecified->Flags == 0)
            {
                *frame.Unspecified = { .Reader = instruction->Source, .LeftBy = static_cast<Address>(flags.High >> 32), .Flags = undefined };
            }
        }

        const Instruction* conditionHandler(const Instruction* instruction, Frame& frame) noexcept
        {
            const Cell& flags = frame.Values[instruction->Operands[0]];
            const auto condition = static_cast<std::uint32_t>(instruction->Immediate);
            noteRead(instruction, frame, flags, conditionFlags(condition));
            put<bool>(frame, instruction->Result, conditionHolds(condition, static_cast<std::uint32_t>(flags.Low)));
            return instruction + 1;
        }

        const Instruction* flagBitHandler(const Instruction* instruction, Frame& frame) noexcept
        {
            const Cell& flags = frame.Values[instruction->Operands[0]];
            noteRead(instruction, frame, flags, std::uint32_t{ 1 } << instruction->Immediate);
            put<bool>(frame, instruction->Result, ((flags.Low >> instruction->Immediate) & 1) != 0);
            return instruction + 1;
        }

        const Instruction* flagsMasked(const Instruction* instruction, Frame& frame) noexcept
        {
            put<std::uint32_t>(frame, instruction->Result, get<std::uint32_t>(frame, instruction->Operands[0]) & StatusMask);
            return instruction + 1;
        }

        // A slot of an array: Immediate holds the first home's offset in its low half and
        // the stride in its high half, Auxiliary the length.
        std::size_t elementOffset(const Instruction* instruction, const Frame& frame) noexcept
        {
            const std::uint32_t index = get<std::uint32_t>(frame, instruction->Operands[0]) % instruction->Auxiliary;
            return static_cast<std::uint32_t>(instruction->Immediate) + static_cast<std::size_t>(index) * (instruction->Immediate >> 32);
        }

        template <std::size_t Size>
        const Instruction* getStateAt(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = fromHome<Size>(frame.State + elementOffset(instruction, frame));
            return instruction + 1;
        }

        template <std::size_t Size>
        const Instruction* setStateAt(const Instruction* instruction, Frame& frame) noexcept
        {
            toHome<Size>(frame.State + elementOffset(instruction, frame), frame.Values[instruction->Operands[1]]);
            return instruction + 1;
        }

        // A stack's operation. Immediate holds three offsets in the state, StackOffsetBits
        // each: of the first entry's home, of the top's, and of the bits that say which
        // entries hold a value. Auxiliary holds the position or the count in its low
        // byte, the length less one in the next, and the stride above them. Operands[1]
        // holds the offset of the cached top's home, NoCachedTop where it has none.
        constexpr unsigned StackOffsetBits = 20;
        constexpr std::uint32_t NoCachedTop = 0xFFFFFFFF;
        constexpr std::uint64_t StackOffsetLimit = std::uint64_t{ 1 } << StackOffsetBits;
        constexpr std::uint32_t StackLengthLimit = 0x100;
        constexpr std::uint32_t StackStrideLimit = 0x10000;

        struct StackAccess
        {
            std::byte* First;
            std::byte* Top;
            std::byte* Held;
            // The cached top's home; null where the stack has none.
            std::byte* Cached;
            // The position from the top, or the count of entries.
            std::uint32_t Given;
            // An entry's number is taken modulo the length: with its bits under Mask.
            std::uint32_t Mask;
            std::uint32_t Stride;

            std::uint32_t top() const noexcept
            {
                std::uint32_t top = 0;
                std::memcpy(&top, Top, sizeof(top));
                return top;
            }

            void setTop(std::uint32_t top) const noexcept
            {
                std::memcpy(Top, &top, sizeof(top));
            }

            // The number of the entry position entries from top.
            std::uint32_t numberOf(std::uint32_t top, std::uint32_t position) const noexcept
            {
                return (top + position) & Mask;
            }

            std::byte* entry(std::uint32_t number) const noexcept
            {
                return First + static_cast<std::size_t>(number) * Stride;
            }

            void hold(std::uint32_t number, bool held) const noexcept
            {
                std::byte& byte = Held[number / 8];
                const auto bit = std::byte{ 1 } << (number % 8);
                byte = held ? (byte | bit) : (byte & ~bit);
            }
        };

        StackAccess stackOf(const Instruction* instruction, const Frame& frame) noexcept
        {
            const std::uint64_t offsets = instruction->Immediate;
            return {
                .First = frame.State + (offsets & (StackOffsetLimit - 1)),
                .Top = frame.State + ((offsets >> StackOffsetBits) & (StackOffsetLimit - 1)),
                .Held = frame.State + ((offsets >> (2 * StackOffsetBits)) & (StackOffsetLimit - 1)),
                .Cached = instruction->Operands[1] == NoCachedTop ? nullptr : frame.State + instruction->Operands[1],
                .Given = instruction->Auxiliary & 0xFF,
                .Mask = (instruction->Auxiliary >> 8) & 0xFF,
                .Stride = instruction->Auxiliary >> 16
            };
        }

        // The home of the entry position entries from the top: the cached top's for the
        // top's, where the stack has one.
        std::byte* entryHome(const StackAccess& stack, std::uint32_t top, std::uint32_t position) noexcept
        {
            return position == 0 && stack.Cached != nullptr ? stack.Cached : stack.entry(stack.numberOf(top, position));
        }

        template <std::size_t Size>
        const Instruction* getStateFromTop(const Instruction* instruction, Frame& frame) noexcept
        {
            const StackAccess stack = stackOf(instruction, frame);
            frame.Values[instruction->Result] = fromHome<Size>(entryHome(stack, stack.top(), stack.Given));
            return instruction + 1;
        }

        template <std::size_t Size>
        const Instruction* setStateFromTop(const Instruction* instruction, Frame& frame) noexcept
        {
            const StackAccess stack = stackOf(instruction, frame);
            const std::uint32_t top = stack.top();
            toHome<Size>(entryHome(stack, top, stack.Given), frame.Values[instruction->Operands[0]]);
            stack.hold(stack.numberOf(top, stack.Given), true);
            return instruction + 1;
        }

        template <std::size_t Size>
        const Instruction* pushState(const Instruction* instruction, Frame& frame) noexcept
        {
            const StackAccess stack = stackOf(instruction, frame);
            const std::uint32_t top = stack.top();
            if (stack.Cached != nullptr)
            {
                std::memcpy(stack.entry(top), stack.Cached, Size);
            }
            const std::uint32_t number = stack.numberOf(top, stack.Mask);
            stack.setTop(number);
            toHome<Size>(entryHome(stack, number, 0), frame.Values[instruction->Operands[0]]);
            stack.hold(number, true);
            return instruction + 1;
        }

        // The cached top, where the stack has one, is loaded from the new top's slot.
        template <std::size_t Size>
        const Instruction* popState(const Instruction* instruction, Frame& frame) noexcept
        {
            const StackAccess stack = stackOf(instruction, frame);
            const std::uint32_t top = stack.top();
            for (std::uint32_t i = 0; i < stack.Given; i++)
            {
                stack.hold(stack.numberOf(top, i), false);
            }
            const std::uint32_t number = stack.numberOf(top, stack.Given);
            stack.setTop(number);
            if (stack.Cached != nullptr)
            {
                std::memcpy(stack.Cached, stack.entry(number), Size);
            }
            return instruction + 1;
        }

        const Instruction* holdState(const Instruction* instruction, Frame& frame) noexcept
        {
            const StackAccess stack = stackOf(instruction, frame);
            const std::uint32_t top = stack.top();
            for (std::uint32_t i = 0; i <= stack.Mask; i++)
            {
                stack.hold(stack.numberOf(top, i), i < stack.Given);
            }
            return instruction + 1;
        }

        const Instruction* constant(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { instruction->Immediate, 0 };
            return instruction + 1;
        }

        // An f80's: its sign and exponent are in Auxiliary.
        const Instruction* constant80(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { instruction->Immediate, instruction->Auxiliary };
            return instruction + 1;
        }

        // Truncation: Immediate is the result's bits.
        const Instruction* mask(const Instruction* instruction, Frame& frame) noexcept
        {
            frame.Values[instruction->Result] = { frame.Values[instruction->Operands[0]].Low & instruction->Immediate, 0 };
            return instruction + 1;
        }

        // Immediate is the field's bits, at bit 0; Auxiliary its offset.
        const Instruction* extract(const Instruction* instruction, Frame& frame) noexcept
        {
            const std::uint64_t value = frame.Values[instruction->Operands[0]].Low;
            frame.Values[instruction->Result] = { (value >> instruction->Auxiliary) & instruction->Immediate, 0 };
            return instruction + 1;
        }

        const Instruction* insert(const Instruction* instruction, Frame& frame) noexcept
        {
            const std::uint64_t value = frame.Values[instruction->Operands[0]].Low;
            const std::uint64_t part = frame.Values[instruction->Operands[1]].Low;
            const std::uint64_t field = instruction->Immediate << instruction->Auxiliary;
            frame.Values[instruction->Result] = { (value & ~field) | ((part << instruction->Auxiliary) & field), 0 };
            return instruction + 1;
        }

        const Instruction* select(const Instruction* instruction, Frame& frame) noexcept
        {
            const bool set = get<bool>(frame, instruction->Operands[0]);
            frame.Values[instruction->Result] = frame.Values[instruction->Operands[set ? 1 : 2]];
            return instruction + 1;
        }

        const Instruction* barrier(const Instruction* instruction, Frame&) noexcept
        {
            return instruction + 1;
        }

        const Instruction* faultIf(const Instruction* instruction, Frame& frame) noexcept
        {
            if (get<bool>(frame, instruction->Operands[0]))
            {
                return stopAt(instruction, frame, StopReason::Fault, static_cast<FaultKind>(instruction->Immediate));
            }
            return instruction + 1;
        }

        const Instruction* leave(Frame& frame, ExitKind kind, Address target, Address next = 0) noexcept
        {
            *frame.Exit = { .Kind = kind, .Target = target, .Next = next };
            return nullptr;
        }

        const Instruction* exitIf(const Instruction* instruction, Frame& frame) noexcept
        {
            if (get<bool>(frame, instruction->Operands[0]))
            {
                return leave(frame, ExitKind::Jump, static_cast<Address>(instruction->Immediate));
            }
            return instruction + 1;
        }

        const Instruction* fence(const Instruction* instruction, Frame&) noexcept
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return instruction + 1;
        }

        const Instruction* jump(const Instruction* instruction, Frame& frame) noexcept
        {
            return leave(frame, ExitKind::Jump, static_cast<Address>(instruction->Immediate));
        }

        const Instruction* branch(const Instruction* instruction, Frame& frame) noexcept
        {
            const bool taken = get<bool>(frame, instruction->Operands[0]);
            return leave(frame, ExitKind::Jump, taken ? static_cast<Address>(instruction->Immediate) : instruction->Auxiliary);
        }

        const Instruction* exitTo(const Instruction* instruction, Frame& frame) noexcept
        {
            return leave(frame, ExitKind::Exit, static_cast<Address>(instruction->Immediate));
        }

        const Instruction* indirect(const Instruction* instruction, Frame& frame) noexcept
        {
            return leave(frame, ExitKind::Indirect, get<Address>(frame, instruction->Operands[0]));
        }

        const Instruction* call(const Instruction* instruction, Frame& frame) noexcept
        {
            return leave(frame, ExitKind::Call, static_cast<Address>(instruction->Immediate), instruction->Auxiliary);
        }

        const Instruction* callIndirect(const Instruction* instruction, Frame& frame) noexcept
        {
            return leave(frame, ExitKind::Call, get<Address>(frame, instruction->Operands[0]), instruction->Auxiliary);
        }

        const Instruction* returnTo(const Instruction* instruction, Frame& frame) noexcept
        {
            return leave(frame, ExitKind::Return, get<Address>(frame, instruction->Operands[0]));
        }

        const Instruction* stop(const Instruction* instruction, Frame& frame) noexcept
        {
            return stopAt(instruction, frame, static_cast<StopReason>(instruction->Immediate), FaultKind::AccessViolation);
        }

        // The handler tables: one handler per type for each opcode.

        template <typename Form>
        constexpr TypeRow integerRow() noexcept
        {
            TypeRow table{};
            table[at(Type::I8)] = &Form::template run<std::uint8_t>;
            table[at(Type::I16)] = &Form::template run<std::uint16_t>;
            table[at(Type::I32)] = &Form::template run<std::uint32_t>;
            table[at(Type::I64)] = &Form::template run<std::uint64_t>;
            return table;
        }

        template <typename Form>
        constexpr TypeRow bitRow() noexcept
        {
            TypeRow table = integerRow<Form>();
            table[at(Type::I1)] = &Form::template run<bool>;
            return table;
        }

        constexpr TypeRow every(Handler handler) noexcept
        {
            TypeRow table{};
            table.fill(handler);
            return table;
        }

        // Of state, by the size of its home, for every type.
        template <template <std::size_t> class Access>
        constexpr TypeRow bySize() noexcept
        {
            TypeRow table{};
            table[at(Type::I8)] = Access<1>::run;
            table[at(Type::I16)] = Access<2>::run;
            table[at(Type::I32)] = Access<4>::run;
            table[at(Type::I64)] = Access<8>::run;
            table[at(Type::F32)] = Access<4>::run;
            table[at(Type::F64)] = Access<8>::run;
            table[at(Type::V128)] = Access<16>::run;
            // An f80 is the first 10 bytes of its home, which is 16 as FXSAVE's registers
            // are: the 6 after are no part of it, and stay what they were. Nor is what a
            // cell holds above an f80's 80 bits, which host code that computes one leaves
            // as it was.
            table[at(Type::F80)] = Access<Float80Size>::run;
            return table;
        }

        template <std::size_t Size>
        struct GetState
        {
            static constexpr Handler run = &getState<Size>;
        };

        template <std::size_t Size>
        struct SetState
        {
            static constexpr Handler run = &setState<Size>;
        };

        template <std::size_t Size>
        struct GetStateAt
        {
            static constexpr Handler run = &getStateAt<Size>;
        };

        template <std::size_t Size>
        struct SetStateAt
        {
            static constexpr Handler run = &setStateAt<Size>;
        };

        template <std::size_t Size>
        struct GetStateFromTop
        {
            static constexpr Handler run = &getStateFromTop<Size>;
        };

        template <std::size_t Size>
        struct SetStateFromTop
        {
            static constexpr Handler run = &setStateFromTop<Size>;
        };

        template <std::size_t Size>
        struct PushState
        {
            static constexpr Handler run = &pushState<Size>;
        };

        template <std::size_t Size>
        struct PopState
        {
            static constexpr Handler run = &popState<Size>;
        };

        HandlerTable makeHandlers() noexcept
        {
            HandlerTable table{};
            table[at(Opcode::Const)] = every(&constant);
            table[at(Opcode::Const)][at(Type::F80)] = &constant80;
            table[at(Opcode::GetState)] = bySize<GetState>();
            table[at(Opcode::GetState)][at(Type::I1)] = &getStateBit;
            table[at(Opcode::SetState)] = bySize<SetState>();
            table[at(Opcode::SetState)][at(Type::I1)] = &setStateBit;
            table[at(Opcode::GetState)][at(Type::Flags)] = &getStateFlags;
            table[at(Opcode::SetState)][at(Type::Flags)] = &setStateFlags;
            table[at(Opcode::GetStateAt)] = bySize<GetStateAt>();
            table[at(Opcode::SetStateAt)] = bySize<SetStateAt>();
            table[at(Opcode::GetStateFromTop)] = bySize<GetStateFromTop>();
            table[at(Opcode::SetStateFromTop)] = bySize<SetStateFromTop>();
            table[at(Opcode::PushState)] = bySize<PushState>();
            table[at(Opcode::PopState)] = bySize<PopState>();
            table[at(Opcode::HoldState)] = every(&holdState);
            table[at(Opcode::Extract)] = every(&extract);
            table[at(Opcode::Insert)] = every(&insert);
            table[at(Opcode::Add)] = integerRow<Binary<Add>>();
            table[at(Opcode::Sub)] = integerRow<Binary<Sub>>();
            table[at(Opcode::Mul)] = integerRow<Binary<Mul>>();
            table[at(Opcode::MulHighUnsigned)] = integerRow<Binary<MulHighUnsigned>>();
            table[at(Opcode::MulHighSigned)] = integerRow<Binary<MulHighSigned>>();
            table[at(Opcode::DivUnsigned)] = integerRow<Divide<false, false>>();
            table[at(Opcode::DivSigned)] = integerRow<Divide<true, false>>();
            table[at(Opcode::RemUnsigned)] = integerRow<Divide<false, true>>();
            table[at(Opcode::RemSigned)] = integerRow<Divide<true, true>>();
            table[at(Opcode::And)] = bitRow<Binary<And>>();
            table[at(Opcode::Or)] = bitRow<Binary<Or>>();
            table[at(Opcode::Xor)] = bitRow<Binary<Xor>>();
            table[at(Opcode::ShiftLeft)] = integerRow<Binary<ShiftLeft>>();
            table[at(Opcode::ShiftRight)] = integerRow<Binary<ShiftRight>>();
            table[at(Opcode::ShiftRightArithmetic)] = integerRow<Binary<ShiftRightArithmetic>>();
            table[at(Opcode::RotateLeft)] = integerRow<Binary<RotateLeft>>();
            table[at(Opcode::RotateRight)] = integerRow<Binary<RotateRight>>();
            table[at(Opcode::Neg)] = integerRow<Unary<Neg>>();
            table[at(Opcode::Not)] = bitRow<Unary<Not>>();
            table[at(Opcode::PopCount)] = integerRow<Unary<PopCount>>();
            table[at(Opcode::LeadingZeros)] = integerRow<Unary<LeadingZeros>>();
            table[at(Opcode::TrailingZeros)] = integerRow<Unary<TrailingZeros>>();
            table[at(Opcode::ByteSwap)] = integerRow<Unary<ByteSwap>>();
            table[at(Opcode::ZeroExtend)] = every(&copy);
            table[at(Opcode::SignExtend)] = integerRow<SignExtend>();
            table[at(Opcode::Truncate)] = every(&mask);
            // Comparisons and flags by their operands' type.
            table[at(Opcode::Equal)] = bitRow<Compare<Equal>>();
            table[at(Opcode::NotEqual)] = bitRow<Compare<NotEqual>>();
            table[at(Opcode::LessUnsigned)] = integerRow<Compare<LessUnsigned>>();
            table[at(Opcode::LessEqualUnsigned)] = integerRow<Compare<LessEqualUnsigned>>();
            table[at(Opcode::LessSigned)] = integerRow<Compare<LessSigned>>();
            table[at(Opcode::LessEqualSigned)] = integerRow<Compare<LessEqualSigned>>();
            table[at(Opcode::Select)] = every(&select);
            table[at(Opcode::AddCarry)] = integerRow<Flag<AddCarry>>();
            table[at(Opcode::AddOverflow)] = integerRow<Flag<AddOverflow>>();
            table[at(Opcode::SubBorrow)] = integerRow<Flag<SubBorrow>>();
            table[at(Opcode::SubOverflow)] = integerRow<Flag<SubOverflow>>();
            table[at(Opcode::FlagsOf)][at(Type::Flags)] = &flagsOfHandler;
            table[at(Opcode::Condition)][at(Type::I1)] = &conditionHandler;
            table[at(Opcode::FlagBit)][at(Type::I1)] = &flagBitHandler;
            table[at(Opcode::FlagsFrom)][at(Type::Flags)] = &flagsMasked;
            table[at(Opcode::FlagsBits)][at(Type::I32)] = &flagsMasked;
            // Loads, stores and atomics are chosen from their own tables, by ordering and
            // operation too.
            table[at(Opcode::CmpXchg)] = integerRow<CompareExchange>();
            table[at(Opcode::CopyMemory)] = integerRow<MemoryCopy>();
            table[at(Opcode::FillMemory)] = integerRow<MemoryFill>();
            table[at(Opcode::Unspecified)][at(Type::Flags)] = &unspecifiedFlags;
            table[at(Opcode::Barrier)] = every(&barrier);
            table[at(Opcode::FaultIf)] = every(&faultIf);
            table[at(Opcode::ExitIf)] = every(&exitIf);
            table[at(Opcode::Fence)] = every(&fence);
            table[at(Opcode::Jump)] = every(&jump);
            table[at(Opcode::Branch)] = every(&branch);
            table[at(Opcode::Exit)] = every(&exitTo);
            table[at(Opcode::Indirect)] = every(&indirect);
            table[at(Opcode::Call)] = every(&call);
            table[at(Opcode::CallIndirect)] = every(&callIndirect);
            table[at(Opcode::Return)] = every(&returnTo);
            table[at(Opcode::Stop)] = every(&stop);
            table[at(Opcode::Bitcast)] = every(&copy);
            addFloatUnit(table);
            return table;
        }

        const HandlerTable s_HandlerTable = makeHandlers();

        // Of every type memory holds: floats as their bits.
        template <typename Form, typename VectorForm>
        constexpr TypeRow memoryRow() noexcept
        {
            TypeRow table = integerRow<Form>();
            table[at(Type::F32)] = &Form::template run<std::uint32_t>;
            table[at(Type::F64)] = &Form::template run<std::uint64_t>;
            table[at(Type::V128)] = &VectorForm::run;
            return table;
        }

        constexpr std::array<TypeRow, 3> LoadTable = {
            memoryRow<Load<Ordering::Local>, LoadVector<Ordering::Local>>(),
            memoryRow<Load<Ordering::Shared>, LoadVector<Ordering::Shared>>(),
            memoryRow<Load<Ordering::Device>, LoadVector<Ordering::Device>>()
        };
        constexpr std::array<TypeRow, 3> StoreTable = {
            memoryRow<Store<Ordering::Local>, StoreVector<Ordering::Local>>(),
            memoryRow<Store<Ordering::Shared>, StoreVector<Ordering::Shared>>(),
            memoryRow<Store<Ordering::Device>, StoreVector<Ordering::Device>>()
        };
        constexpr std::array<TypeRow, static_cast<std::size_t>(AtomicOperation::Count)> AtomicTable = {
            integerRow<Atomic<AtomicOperation::Add>>(),
            integerRow<Atomic<AtomicOperation::And>>(),
            integerRow<Atomic<AtomicOperation::Or>>(),
            integerRow<Atomic<AtomicOperation::Xor>>(),
            integerRow<Atomic<AtomicOperation::Exchange>>()
        };

        // How each opcode's handler is chosen, and its immediates made ready for it: a
        // selector per opcode, from a table as the handlers are.

        using Selector = Handler (*)(const Block&, const Operation&, Instruction&);

        Handler byResultType(const Block&, const Operation& operation, Instruction&)
        {
            return s_HandlerTable[at(operation.Code)][at(operation.DataType)];
        }

        Handler byOperandType(const Block& block, const Operation& operation, Instruction&)
        {
            return s_HandlerTable[at(operation.Code)][at(block.Operations[operation.Operands[0]].DataType)];
        }

        Handler slotAccess(const Block& block, const Operation& operation, Instruction& instruction)
        {
            const Slot& slot = block.Layout->slot(static_cast<std::uint32_t>(operation.Immediate));
            instruction.Immediate = slot.Home.Offset;
            instruction.Auxiliary = slot.Home.Bit;
            return s_HandlerTable[at(operation.Code)][at(slot.DataType)];
        }

        Handler slotArrayAccess(const Block& block, const Operation& operation, Instruction& instruction)
        {
            const SlotArray& array = *block.Layout->arrayAt(static_cast<std::uint32_t>(operation.Immediate));
            const Slot& first = block.Layout->slot(array.First);
            instruction.Immediate = first.Home.Offset | (std::uint64_t{ array.Stride } << 32);
            instruction.Auxiliary = array.Length;
            return s_HandlerTable[at(operation.Code)][at(first.DataType)];
        }

        // None where the layout's offsets, length or stride are more than an instruction
        // holds.
        Handler stackAccess(const Block& block, const Operation& operation, Instruction& instruction)
        {
            const StateLayout& layout = *block.Layout;
            const SlotArray& array = *layout.arrayAt(static_cast<std::uint32_t>(operation.Immediate));
            const Slot& first = layout.slot(array.First);
            const std::uint64_t top = layout.slot(array.Top).Home.Offset;
            const std::uint64_t held = layout.slot(array.Held).Home.Offset;
            if (first.Home.Offset >= StackOffsetLimit || top >= StackOffsetLimit || held >= StackOffsetLimit || array.Length >= StackLengthLimit || array.Stride >= StackStrideLimit)
            {
                return nullptr;
            }
            instruction.Immediate = first.Home.Offset | (top << StackOffsetBits) | (held << (2 * StackOffsetBits));
            instruction.Operands[1] = array.Cached == NoSlot ? NoCachedTop : layout.slot(array.Cached).Home.Offset;
            instruction.Auxiliary = operation.Auxiliary | ((array.Length - 1) << 8) | (array.Stride << 16);
            return s_HandlerTable[at(operation.Code)][at(first.DataType)];
        }

        Handler bitField(const Block&, const Operation& operation, Instruction& instruction)
        {
            instruction.Immediate = lowBits(operation.Auxiliary);
            instruction.Auxiliary = static_cast<std::uint32_t>(operation.Immediate);
            return s_HandlerTable[at(operation.Code)][at(operation.DataType)];
        }

        Handler truncation(const Block&, const Operation& operation, Instruction& instruction)
        {
            instruction.Immediate = lowBits(bitWidth(operation.DataType));
            return s_HandlerTable[at(operation.Code)][at(operation.DataType)];
        }

        Handler signExtension(const Block& block, const Operation& operation, Instruction& instruction)
        {
            instruction.Auxiliary = 64 - bitWidth(block.Operations[operation.Operands[0]].DataType);
            return s_HandlerTable[at(operation.Code)][at(operation.DataType)];
        }

        Handler load(const Block&, const Operation& operation, Instruction&)
        {
            return LoadTable[operation.Auxiliary & OrderingMask][at(operation.DataType)];
        }

        Handler store(const Block&, const Operation& operation, Instruction&)
        {
            return StoreTable[operation.Auxiliary & OrderingMask][at(operation.DataType)];
        }

        Handler atomic(const Block&, const Operation& operation, Instruction&)
        {
            return AtomicTable[operation.Immediate][at(operation.DataType)];
        }

        // ftoi: Auxiliary is the result's width.
        Handler floatToInt(const Block& block, const Operation& operation, Instruction& instruction)
        {
            instruction.Auxiliary = bitWidth(operation.DataType);
            return s_HandlerTable[at(operation.Code)][at(block.Operations[operation.Operands[0]].DataType)];
        }

        // itof: Auxiliary is the operand's width.
        Handler intToFloat(const Block& block, const Operation& operation, Instruction& instruction)
        {
            instruction.Auxiliary = bitWidth(block.Operations[operation.Operands[0]].DataType);
            return s_HandlerTable[at(operation.Code)][at(operation.DataType)];
        }

        // fconvert: Auxiliary is the operand's type.
        Handler floatConversion(const Block& block, const Operation& operation, Instruction& instruction)
        {
            instruction.Auxiliary = static_cast<std::uint32_t>(block.Operations[operation.Operands[0]].DataType);
            return s_HandlerTable[at(operation.Code)][at(operation.DataType)];
        }

        Handler byLaneFormat(const Block&, const Operation& operation, Instruction&)
        {
            return vectorUnit()[at(operation.Code)][operation.Auxiliary];
        }

        std::array<Selector, OpcodeCount> makeSelectors() noexcept
        {
            std::array<Selector, OpcodeCount> table{};
            table.fill(&byResultType);
            table[at(Opcode::GetState)] = &slotAccess;
            table[at(Opcode::SetState)] = &slotAccess;
            table[at(Opcode::GetStateAt)] = &slotArrayAccess;
            table[at(Opcode::SetStateAt)] = &slotArrayAccess;
            for (const Opcode code : { Opcode::GetStateFromTop, Opcode::SetStateFromTop, Opcode::PushState, Opcode::PopState, Opcode::HoldState })
            {
                table[at(code)] = &stackAccess;
            }
            table[at(Opcode::Extract)] = &bitField;
            table[at(Opcode::Insert)] = &bitField;
            table[at(Opcode::Truncate)] = &truncation;
            table[at(Opcode::SignExtend)] = &signExtension;
            for (const Opcode code : { Opcode::Equal, Opcode::NotEqual, Opcode::LessUnsigned, Opcode::LessEqualUnsigned, Opcode::LessSigned, Opcode::LessEqualSigned, Opcode::AddCarry, Opcode::AddOverflow, Opcode::SubBorrow, Opcode::SubOverflow })
            {
                table[at(code)] = &byOperandType;
            }
            table[at(Opcode::Load)] = &load;
            table[at(Opcode::Store)] = &store;
            table[at(Opcode::AtomicRMW)] = &atomic;
            for (const Opcode code : { Opcode::FCmpEqual, Opcode::FCmpLess, Opcode::FCmpLessEqual, Opcode::FCmpUnordered })
            {
                table[at(code)] = &byOperandType;
            }
            table[at(Opcode::FloatToInt)] = &floatToInt;
            table[at(Opcode::IntToFloat)] = &intToFloat;
            table[at(Opcode::FConvert)] = &floatConversion;
            for (std::size_t code = 0; code < OpcodeCount; code++)
            {
                switch (OpcodeTable[code].Shape)
                {
                case Shape::VectorUnary:
                case Shape::VectorBinary:
                case Shape::VectorRound:
                case Shape::VectorShift:
                case Shape::ExtractLane:
                case Shape::InsertLane:
                case Shape::SignMask:
                    table[code] = &byLaneFormat;
                    break;
                default:
                    break;
                }
            }
            return table;
        }

        const std::array<Selector, OpcodeCount> s_SelectorTable = makeSelectors();
    }

    Result<PreparedBlock> Interpreter::prepare(const Block& block)
    {
        if (auto verified = verify(block); !verified)
        {
            return std::unexpected(verified.error());
        }
        PreparedBlock prepared{ .Start = block.Start, .Instructions = {} };
        prepared.Instructions.reserve(block.Operations.size());
        for (std::uint32_t index = 0; index < block.Operations.size(); index++)
        {
            const Operation& operation = block.Operations[index];
            Instruction instruction{
                .Run = nullptr,
                .Result = index,
                .Operands = operation.Operands,
                .Immediate = operation.Immediate,
                .Auxiliary = operation.Auxiliary,
                .Source = operation.Source
            };
            instruction.Run = s_SelectorTable[at(operation.Code)](block, operation, instruction);
            if (instruction.Run == nullptr)
            {
                return fail(ErrorCode::Unsupported, std::format("bil: block 0x{:08X}: operation %{}: no handler for {}.{}", block.Start, index, info(operation.Code).Name, typeName(operation.DataType)));
            }
            prepared.Instructions.push_back(instruction);
        }
        return prepared;
    }

    void MemoryJournal::noteStore(Address at, std::uint32_t size) noexcept
    {
        Pending = Store{ .At = at, .Size = size, .Before = {} };
        std::memcpy(Pending.Before.data(), toPointer<const void>(at), size);
    }

    void MemoryJournal::stored() noexcept
    {
        Stores.push_back(Pending);
    }

    void MemoryJournal::undo() noexcept
    {
        for (auto entry = Stores.rbegin(); entry != Stores.rend(); ++entry)
        {
            std::memcpy(toPointer<void>(entry->At), entry->Before.data(), entry->Size);
        }
        Stores.clear();
    }

    BlockExit Interpreter::run(const PreparedBlock& block, void* state, MemoryJournal* journal)
    {
        if (m_Values.size() < block.Instructions.size())
        {
            m_Values.resize(block.Instructions.size());
        }
        m_Exit = {};
        m_Unspecified = {};
        m_Frame = { .Values = m_Values.data(), .State = static_cast<std::byte*>(state), .Exit = &m_Exit, .Current = nullptr, .Journal = journal, .StatusUndefined = 0, .Unspecified = &m_Unspecified };
        const Instruction* next = block.Instructions.data();
        while (next != nullptr)
        {
            // In the frame, which every handler is given, so that it is stored before each
            // runs: a fault does not return here.
            m_Frame.Current = next;
            next = next->Run(next, m_Frame);
        }
        return m_Exit;
    }
}
