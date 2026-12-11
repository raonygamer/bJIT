#include "magnum/BlockPass.hpp"

#include <cstdint>
#include <optional>

namespace bjit::magnum
{
    bool assumeEntryState(bil::Block& block, std::uint32_t slot, std::uint64_t value)
    {
        bool assumed = false;
        for (bil::Operation& operation : block.Operations)
        {
            if (operation.Code == bil::Opcode::GetState && operation.Immediate == slot)
            {
                operation = { .Code = bil::Opcode::Const, .DataType = operation.DataType, .Operands = {}, .Immediate = value, .Auxiliary = 0, .Source = operation.Source };
                assumed = true;
                continue;
            }
            // Past a write of the slot, or of any slot an operation does not name, or a
            // barrier, which hooks and watches may change state at, the slot holds what
            // the block's code gave it.
            const bool written = operation.Code == bil::Opcode::SetState ? operation.Immediate == slot : operation.Code != bil::Opcode::SetStateAt && bil::has(bil::effects(operation.Code), bil::Effect::WritesState);
            if (written || operation.Code == bil::Opcode::Barrier)
            {
                break;
            }
        }
        return assumed;
    }

    void eliminateUnchangedState(bil::Block& block, std::uint32_t slot, std::uint64_t value)
    {
        std::optional<std::uint64_t> held = value;
        for (bil::Operation& operation : block.Operations)
        {
            if (operation.Code == bil::Opcode::SetState && operation.Immediate == slot)
            {
                const bil::Operation& stored = block.Operations[operation.Operands[0]];
                const std::optional<std::uint64_t> constant = stored.Code == bil::Opcode::Const ? std::optional(stored.Immediate) : std::nullopt;
                if (constant && constant == held)
                {
                    // Computes a constant nothing reads, which eliminateDeadOperations
                    // removes.
                    operation = { .Code = bil::Opcode::Const, .DataType = operation.DataType, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = operation.Source };
                    continue;
                }
                held = constant;
                continue;
            }
            const bool written = operation.Code != bil::Opcode::SetState && operation.Code != bil::Opcode::SetStateAt && bil::has(bil::effects(operation.Code), bil::Effect::WritesState);
            if (written || operation.Code == bil::Opcode::Barrier)
            {
                held.reset();
            }
        }
    }

    std::optional<std::uint64_t> stateAtExit(const bil::Block& block, std::uint32_t slot, std::optional<std::uint64_t> entered)
    {
        std::optional<std::uint64_t> held = entered;
        for (const bil::Operation& operation : block.Operations)
        {
            if (operation.Code == bil::Opcode::SetState && operation.Immediate == slot)
            {
                const bil::Operation& stored = block.Operations[operation.Operands[0]];
                held = stored.Code == bil::Opcode::Const ? std::optional(stored.Immediate) : std::nullopt;
                continue;
            }
            const bool written = operation.Code != bil::Opcode::SetState && operation.Code != bil::Opcode::SetStateAt && bil::has(bil::effects(operation.Code), bil::Effect::WritesState);
            if (written || operation.Code == bil::Opcode::Barrier)
            {
                held.reset();
            }
        }
        return held;
    }
}
