#include "lower/Demand.hpp"

#include "lower/Form.hpp"

#include <cstddef>

namespace bjit::lower
{
    Demand demand(const CoverSource& source, std::span<const Form* const> chosen, bool plain, bool immediates)
    {
        const std::size_t count = source.Code.Operations.size();
        Demand demanded{ .Conditional = std::vector<bool>(count, false), .Registered = std::vector<bool>(count, plain) };
        // In bIL's order, an operand's before its user's.
        for (std::size_t index = 0; index < count; index++)
        {
            const bil::Operation& operation = source.Code.Operations[index];
            const Form& form = *chosen[index];
            demanded.Conditional[index] = form.Left == ConditionLeft::Own || (form.Left == ConditionLeft::Operand && demanded.Conditional[operation.Operands[0]]);
            const std::uint32_t operands = bil::info(operation.Code).OperandCount;
            const std::uint8_t immediate = immediates && form.ImmediatesRead != nullptr ? form.ImmediatesRead(source, static_cast<std::uint32_t>(index)) : std::uint8_t{ 0 };
            for (std::uint32_t operand = 0; operand < operands; operand++)
            {
                const std::uint32_t value = operation.Operands[operand];
                const bool read = (form.ConditionsRead & (1u << operand)) != 0;
                if ((immediate & (1u << operand)) != 0)
                {
                    continue;
                }
                if (!read || !demanded.Conditional[value])
                {
                    demanded.Registered[value] = true;
                }
            }
        }
        return demanded;
    }
}
