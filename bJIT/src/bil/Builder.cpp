#include "bil/Builder.hpp"

namespace bjit::bil
{
    Value Builder::append(Operation operation)
    {
        operation.Source = m_Source;
        m_Block.Operations.push_back(operation);
        return { static_cast<std::uint32_t>(m_Block.Operations.size() - 1) };
    }

    Value Builder::constant(Type type, std::uint64_t value)
    {
        return append({ .Code = Opcode::Const, .DataType = type, .Immediate = value });
    }

    Value Builder::constant80(std::uint64_t significand, std::uint16_t top)
    {
        return append({ .Code = Opcode::Const, .DataType = Type::F80, .Immediate = significand, .Auxiliary = top });
    }

    Value Builder::emit(Opcode code, Type type, std::initializer_list<Value> operands, std::uint64_t immediate, std::uint32_t auxiliary)
    {
        Operation operation{ .Code = code, .DataType = type, .Immediate = immediate, .Auxiliary = auxiliary };
        std::uint32_t i = 0;
        for (const Value operand : operands)
        {
            operation.Operands[i++] = operand.Index;
        }
        return append(operation);
    }

    Value Builder::vector(Opcode code, LaneFormat lanes, std::initializer_list<Value> operands, std::uint64_t immediate)
    {
        Type type = Type::V128;
        if (code == Opcode::ExtractLane)
        {
            type = laneType(lanes);
        }
        else if (code == Opcode::SignMask)
        {
            type = Type::I32;
        }
        return emit(code, type, operands, immediate, static_cast<std::uint32_t>(lanes));
    }

    Value Builder::getState(std::uint32_t slot)
    {
        return append({ .Code = Opcode::GetState, .DataType = m_Block.Layout->slot(slot).DataType, .Immediate = slot });
    }

    void Builder::setState(std::uint32_t slot, Value value)
    {
        append({ .Code = Opcode::SetState, .DataType = m_Block.typeOf(value), .Operands = { value.Index }, .Immediate = slot });
    }

    Value Builder::getStateAt(std::uint32_t array, Value index)
    {
        return append({ .Code = Opcode::GetStateAt, .DataType = m_Block.Layout->slot(array).DataType, .Operands = { index.Index }, .Immediate = array });
    }

    void Builder::setStateAt(std::uint32_t array, Value index, Value value)
    {
        append({ .Code = Opcode::SetStateAt, .DataType = m_Block.typeOf(value), .Operands = { index.Index, value.Index }, .Immediate = array });
    }

    Value Builder::getStateFromTop(std::uint32_t array, std::uint32_t position)
    {
        return append({ .Code = Opcode::GetStateFromTop, .DataType = m_Block.Layout->slot(array).DataType, .Immediate = array, .Auxiliary = position });
    }

    void Builder::setStateFromTop(std::uint32_t array, std::uint32_t position, Value value)
    {
        append({ .Code = Opcode::SetStateFromTop, .DataType = m_Block.typeOf(value), .Operands = { value.Index }, .Immediate = array, .Auxiliary = position });
    }

    void Builder::pushState(std::uint32_t array, Value value)
    {
        append({ .Code = Opcode::PushState, .DataType = m_Block.typeOf(value), .Operands = { value.Index }, .Immediate = array });
    }

    void Builder::popState(std::uint32_t array, std::uint32_t count)
    {
        append({ .Code = Opcode::PopState, .Immediate = array, .Auxiliary = count });
    }

    void Builder::holdState(std::uint32_t array, std::uint32_t count)
    {
        append({ .Code = Opcode::HoldState, .Immediate = array, .Auxiliary = count });
    }

    Value Builder::extract(Type type, Value value, std::uint32_t offset, std::uint32_t width)
    {
        return append({ .Code = Opcode::Extract, .DataType = type, .Operands = { value.Index }, .Immediate = offset, .Auxiliary = width });
    }

    Value Builder::insert(Value value, Value part, std::uint32_t offset, std::uint32_t width)
    {
        return append({ .Code = Opcode::Insert, .DataType = m_Block.typeOf(value), .Operands = { value.Index, part.Index }, .Immediate = offset, .Auxiliary = width });
    }

    Value Builder::unary(Opcode code, Value value)
    {
        return append({ .Code = code, .DataType = m_Block.typeOf(value), .Operands = { value.Index } });
    }

    Value Builder::binary(Opcode code, Value left, Value right)
    {
        return append({ .Code = code, .DataType = m_Block.typeOf(left), .Operands = { left.Index, right.Index } });
    }

    Value Builder::compare(Opcode code, Value left, Value right)
    {
        return append({ .Code = code, .DataType = Type::I1, .Operands = { left.Index, right.Index } });
    }

    Value Builder::flag(Opcode code, Value left, Value right, Value carry)
    {
        return append({ .Code = code, .DataType = Type::I1, .Operands = { left.Index, right.Index, carry.Index } });
    }

    Value Builder::flagsOf(FlagsKind kind, std::initializer_list<Value> data, std::optional<Value> before)
    {
        Operation operation{ .Code = Opcode::FlagsOf, .DataType = Type::Flags };
        std::uint32_t count = 0;
        for (const Value value : data)
        {
            operation.Operands[count++] = value.Index;
        }
        if (before)
        {
            operation.Operands[count++] = before->Index;
        }
        operation.Auxiliary = flagsAuxiliary(kind, m_Block.typeOf(*data.begin()));
        return append(operation);
    }

    Value Builder::condition(std::uint32_t code, Value flags)
    {
        return append({ .Code = Opcode::Condition, .DataType = Type::I1, .Operands = { flags.Index }, .Immediate = code });
    }

    Value Builder::flagBit(Value flags, Flag flag)
    {
        return append({ .Code = Opcode::FlagBit, .DataType = Type::I1, .Operands = { flags.Index }, .Immediate = static_cast<std::uint64_t>(flag) });
    }

    Value Builder::convert(Opcode code, Type type, Value value)
    {
        return append({ .Code = code, .DataType = type, .Operands = { value.Index } });
    }

    Value Builder::select(Value condition, Value whenSet, Value otherwise)
    {
        return append({ .Code = Opcode::Select, .DataType = m_Block.typeOf(whenSet), .Operands = { condition.Index, whenSet.Index, otherwise.Index } });
    }

    Value Builder::load(Type type, Value address, Ordering ordering)
    {
        return append({ .Code = Opcode::Load, .DataType = type, .Operands = { address.Index }, .Auxiliary = static_cast<std::uint32_t>(ordering) });
    }

    void Builder::store(Value address, Value value, Ordering ordering, std::uint32_t facts)
    {
        append({ .Code = Opcode::Store, .DataType = m_Block.typeOf(value), .Operands = { address.Index, value.Index }, .Auxiliary = static_cast<std::uint32_t>(ordering) | facts });
    }

    Value Builder::atomic(AtomicOperation operation, Value address, Value value)
    {
        return append({ .Code = Opcode::AtomicRMW, .DataType = m_Block.typeOf(value), .Operands = { address.Index, value.Index }, .Immediate = static_cast<std::uint64_t>(operation) });
    }

    Value Builder::compareExchange(Value address, Value expected, Value desired)
    {
        return append({ .Code = Opcode::CmpXchg, .DataType = m_Block.typeOf(desired), .Operands = { address.Index, expected.Index, desired.Index } });
    }

    void Builder::copyMemory(Type type, Value destination, Value source, Value count, Ordering ordering)
    {
        append({ .Code = Opcode::CopyMemory, .DataType = type, .Operands = { destination.Index, source.Index, count.Index }, .Auxiliary = static_cast<std::uint32_t>(ordering) });
    }

    void Builder::fillMemory(Value destination, Value value, Value count, Ordering ordering)
    {
        append({ .Code = Opcode::FillMemory, .DataType = m_Block.typeOf(value), .Operands = { destination.Index, value.Index, count.Index }, .Auxiliary = static_cast<std::uint32_t>(ordering) });
    }

    void Builder::barrier()
    {
        append({ .Code = Opcode::Barrier });
    }

    void Builder::faultIf(Value condition, FaultKind kind)
    {
        append({ .Code = Opcode::FaultIf, .Operands = { condition.Index }, .Immediate = static_cast<std::uint64_t>(kind) });
    }

    void Builder::exitIf(Value condition, Address target)
    {
        append({ .Code = Opcode::ExitIf, .Operands = { condition.Index }, .Immediate = target });
    }

    void Builder::fence()
    {
        append({ .Code = Opcode::Fence });
    }

    void Builder::jump(Address target)
    {
        append({ .Code = Opcode::Jump, .Immediate = target });
    }

    void Builder::branch(Value condition, Address taken, Address notTaken)
    {
        append({ .Code = Opcode::Branch, .Operands = { condition.Index }, .Immediate = taken, .Auxiliary = notTaken });
    }

    void Builder::exit(Address target)
    {
        append({ .Code = Opcode::Exit, .Immediate = target });
    }

    void Builder::indirect(Value target)
    {
        append({ .Code = Opcode::Indirect, .Operands = { target.Index } });
    }

    void Builder::call(Address target, Address next)
    {
        append({ .Code = Opcode::Call, .Immediate = target, .Auxiliary = next });
    }

    void Builder::callIndirect(Value target, Address next)
    {
        append({ .Code = Opcode::CallIndirect, .Operands = { target.Index }, .Auxiliary = next });
    }

    void Builder::returnTo(Value target)
    {
        append({ .Code = Opcode::Return, .Operands = { target.Index } });
    }

    void Builder::stop(StopReason reason)
    {
        append({ .Code = Opcode::Stop, .Immediate = static_cast<std::uint64_t>(reason) });
    }
}
