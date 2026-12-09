#include "magnum/BlockPass.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <vector>

namespace bjit::magnum
{
    namespace
    {
        using bil::Opcode;
        using bil::Operation;

        // The operations with a value that do something besides computing it: atomic accesses,
        // and divisions, which fault where an i386's do.
        constexpr Opcode EffectTable[] = {
            Opcode::AtomicRMW,
            Opcode::CmpXchg,
            Opcode::DivUnsigned,
            Opcode::DivSigned,
            Opcode::RemUnsigned,
            Opcode::RemSigned,
        };

        bool hasEffect(Opcode code)
        {
            return !bil::info(code).HasResult || std::ranges::find(EffectTable, code) != std::end(EffectTable);
        }
    }

    void eliminateDeadOperations(bil::Block& block)
    {
        std::vector<Operation>& operations = block.Operations;
        thread_local std::vector<std::uint32_t> s_Number;
        std::vector<std::uint32_t>& number = s_Number;
        // Marks the operations kept, from the last, which are used only by later ones.
        number.assign(operations.size(), 0);
        for (std::uint32_t at = static_cast<std::uint32_t>(operations.size()); at-- > 0;)
        {
            const Operation& operation = operations[at];
            if (number[at] == 0 && !hasEffect(operation.Code))
            {
                continue;
            }
            number[at] = 1;
            const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                number[operation.Operands[i]] = 1;
            }
        }
        std::uint32_t kept = 0;
        for (std::uint32_t at = 0; at < operations.size(); at++)
        {
            if (number[at] == 0)
            {
                continue;
            }
            Operation operation = operations[at];
            const std::uint32_t operandCount = bil::info(operation.Code).OperandCount;
            for (std::uint32_t i = 0; i < operandCount; i++)
            {
                operation.Operands[i] = number[operation.Operands[i]];
            }
            number[at] = kept;
            operations[kept++] = operation;
        }
        operations.resize(kept);
    }

}
