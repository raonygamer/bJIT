#include "lower/Builder.hpp"

namespace bjit::lower
{
    std::uint32_t Builder::add(bil::Type type)
    {
        m_Block.Registers.push_back({ .Class = classOf(type), .Type = type });
        return static_cast<std::uint32_t>(m_Block.Registers.size() - 1);
    }

    void Builder::copy(Operand to, Operand from, std::uint32_t operation)
    {
        to.Access = Access::Write;
        from.Access = Access::Read;
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Copy;
        instruction.OperandCount = 2;
        instruction.Operands[0] = to;
        instruction.Operands[1] = from;
        instruction.Operation = operation;
    }

    void Builder::marker(const Marker& marker)
    {
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Marker;
        instruction.Detail = static_cast<std::uint32_t>(m_Block.Markers.size());
        m_Block.Markers.push_back(marker);
    }

    void Builder::call(const GenericCall& call, std::optional<std::uint32_t> result, std::span<const std::uint32_t> operands, std::uint32_t operation)
    {
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Call;
        instruction.Detail = static_cast<std::uint32_t>(m_Block.Calls.size());
        instruction.Operation = operation;
        if (result)
        {
            instruction.Operands[instruction.OperandCount++] = virtualOperand(*result, Access::Write);
        }
        for (const std::uint32_t operand : operands)
        {
            instruction.Operands[instruction.OperandCount++] = virtualOperand(operand, Access::Read);
        }
        m_Block.Calls.push_back(call);
    }

    void Builder::exit(ExitCode code, ExitCondition condition, std::uint32_t operation, Address target, Address returns, bool statusLeft)
    {
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Exit;
        instruction.Exit = code;
        instruction.Condition = condition;
        instruction.Detail = target;
        instruction.Returns = returns;
        instruction.Operation = operation;
        instruction.StatusLeft = statusLeft;
    }

    void Builder::stop(const StopRecord& record, std::uint32_t operation, bool statusLeft)
    {
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Exit;
        instruction.Exit = ExitCode::Stop;
        instruction.Condition = ExitCondition::Always;
        instruction.Detail = static_cast<std::uint32_t>(m_Block.Stops.size());
        instruction.Operation = operation;
        instruction.StatusLeft = statusLeft;
        m_Block.Stops.push_back(record);
    }

    std::uint32_t Builder::label()
    {
        return m_Block.LabelCount++;
    }

    void Builder::bind(std::uint32_t label)
    {
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Label;
        instruction.Detail = label;
    }

    void Builder::host(std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation, std::uint32_t landing)
    {
        Instruction& instruction = m_Block.Instructions.emplace_back();
        instruction.Kind = InstructionKind::Host;
        instruction.Code = code;
        instruction.Width = width;
        instruction.Operation = operation;
        instruction.Landing = landing;
        for (const Operand& operand : operands)
        {
            // More than an instruction holds are counted, for Verifier to tell.
            if (instruction.OperandCount < MaxOperandCount)
            {
                instruction.Operands[instruction.OperandCount] = operand;
            }
            instruction.OperandCount++;
        }
    }

    std::uint32_t Builder::flags()
    {
        m_Block.Registers.push_back({ .Class = RegisterClass::Flags, .Type = bil::Type::Flags });
        return static_cast<std::uint32_t>(m_Block.Registers.size() - 1);
    }

    void Builder::leaving(std::uint32_t flags, std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation, std::uint32_t landing)
    {
        host(code, width, operands, operation, landing);
        m_Block.Instructions.back().FlagsWritten = flags;
    }

    void Builder::conditional(std::uint16_t code, std::uint8_t condition, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation, std::uint32_t flags, std::uint32_t landing)
    {
        host(code, width, operands, operation, landing);
        Instruction& instruction = m_Block.Instructions.back();
        instruction.FlagCondition = condition;
        instruction.FlagsRead = flags;
    }

    void Builder::needing(std::uint32_t flags, std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation, std::uint32_t landing)
    {
        host(code, width, operands, operation, landing);
        m_Block.Instructions.back().FlagsRead = flags;
    }

    void Builder::passing(std::uint32_t read, std::uint32_t written, std::uint16_t code, std::uint8_t width, std::initializer_list<Operand> operands, std::uint32_t operation, std::uint32_t landing)
    {
        host(code, width, operands, operation, landing);
        m_Block.Instructions.back().FlagsRead = read;
        m_Block.Instructions.back().FlagsWritten = written;
    }

    void Builder::truth(std::uint32_t flags, std::uint8_t condition, std::uint32_t value)
    {
        m_Block.Truths.push_back({ .Flags = flags, .Condition = condition, .Value = value });
    }
}
