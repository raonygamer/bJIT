#pragma once

#include "bil/Block.hpp"

#include <bjit/Execution.hpp>

#include <cstdint>
#include <initializer_list>
#include <optional>

namespace bjit::bil
{
    // Appends operations to a block. It checks nothing: Verifier does, once the block is written.
    class Builder
    {
    public:
        explicit Builder(Block& block) noexcept :
            m_Block(block)
        {
        }

        // The block appended to.
        const Block& block() const noexcept
        {
            return m_Block;
        }

        // The guest instruction the operations appended next are lifted from.
        void setSource(Address source) noexcept
        {
            m_Source = source;
        }

        Value constant(Type type, std::uint64_t value);
        // An f80: its significand, and its sign and exponent.
        Value constant80(std::uint64_t significand, std::uint16_t top);

        // Any operation, of a result type, operands, and immediates as Opcode describes; for the
        // operations that have no method of their own.
        Value emit(Opcode code, Type type, std::initializer_list<Value> operands, std::uint64_t immediate = 0, std::uint32_t auxiliary = 0);
        // A v128 operation of lanes.
        Value vector(Opcode code, LaneFormat lanes, std::initializer_list<Value> operands, std::uint64_t immediate = 0);

        Value getState(std::uint32_t slot);
        void setState(std::uint32_t slot, Value value);
        // Of the slot array whose first slot is array.
        Value getStateAt(std::uint32_t array, Value index);
        void setStateAt(std::uint32_t array, Value index, Value value);
        // Of the stack whose first slot is array: the entry position entries from its
        // top, read and written; a value pushed; count entries popped; and the stack's
        // depth, count entries from the top holding a value.
        Value getStateFromTop(std::uint32_t array, std::uint32_t position);
        void setStateFromTop(std::uint32_t array, std::uint32_t position, Value value);
        void pushState(std::uint32_t array, Value value);
        void popState(std::uint32_t array, std::uint32_t count);
        void holdState(std::uint32_t array, std::uint32_t count);

        Value extract(Type type, Value value, std::uint32_t offset, std::uint32_t width);
        Value insert(Value value, Value part, std::uint32_t offset, std::uint32_t width);

        // Of the shapes Unary, Binary, Compare and Flag: the result's type follows the
        // first operand's, or is i1.
        Value unary(Opcode code, Value value);
        Value binary(Opcode code, Value left, Value right);
        Value compare(Opcode code, Value left, Value right);
        Value flag(Opcode code, Value left, Value right, Value carry);
        // The flags an operation of kind leaves, of data, and before where the kind takes
        // the flags before it.
        Value flagsOf(FlagsKind kind, std::initializer_list<Value> data, std::optional<Value> before = std::nullopt);
        // Whether the i386 condition, by its Jcc number, holds of flags.
        Value condition(std::uint32_t code, Value flags);
        Value flagBit(Value flags, Flag flag);
        // ZeroExtend, SignExtend or Truncate, to type.
        Value convert(Opcode code, Type type, Value value);
        Value select(Value condition, Value whenSet, Value otherwise);

        Value load(Type type, Value address, Ordering ordering);
        // Facts, bits of MemoryFactMask, of the address.
        void store(Value address, Value value, Ordering ordering, std::uint32_t facts = 0);
        Value atomic(AtomicOperation operation, Value address, Value value);
        Value compareExchange(Value address, Value expected, Value desired);
        // Elements of type, as many as the i64 count, signed for their direction.
        void copyMemory(Type type, Value destination, Value source, Value count, Ordering ordering);
        void fillMemory(Value destination, Value value, Value count, Ordering ordering);

        void barrier();
        void faultIf(Value condition, FaultKind kind);
        void exitIf(Value condition, Address target);
        void fence();

        void jump(Address target);
        void branch(Value condition, Address taken, Address notTaken);
        void exit(Address target);
        void indirect(Value target);
        void call(Address target, Address next);
        void callIndirect(Value target, Address next);
        void returnTo(Value target);
        void stop(StopReason reason);

    private:
        Value append(Operation operation);

        Block& m_Block;
        Address m_Source = 0;
    };
}
