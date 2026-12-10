#include "lower/Expansion.hpp"

#include "bil/Builder.hpp"
#include "lower/Host.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace bjit::lower
{
    namespace
    {
        // An expansion: appends to out what computes operation's value, of operands, the
        // operation's own as the copy has them, and returns that value; for an operation of
        // no value, any of those it appended. Each is written from the definition it
        // expands, and leaves its own values where the definition leaves one unspecified.
        using Expander = bil::Value (*)(bil::Builder& out, const bil::Operation& operation, std::span<const bil::Value> operands);

        Expander expanderOf(const bil::Operation&) noexcept
        {
            return nullptr;
        }
    }

    bool expandable(const bil::Operation& operation) noexcept
    {
        return expanderOf(operation) != nullptr;
    }

    std::optional<bil::Block> expand(const bil::Block& code, const Host& host, LoweringExpansion expansion)
    {
        const auto expanded = [&](const bil::Operation& operation)
        {
            if (!expandable(operation))
            {
                return false;
            }
            return expansion == LoweringExpansion::All || (host.Legal != nullptr && host.Legal(operation) == Legality::Expanded);
        };
        if (std::ranges::none_of(code.Operations, expanded))
        {
            return std::nullopt;
        }
        bil::Block out{ .Layout = code.Layout, .Start = code.Start, .Operations = {} };
        out.Operations.reserve(code.Operations.size());
        bil::Builder builder(out);
        // Where each of code's values is in the copy.
        std::vector<std::uint32_t> moved(code.Operations.size());
        for (std::uint32_t index = 0; index < code.Operations.size(); index++)
        {
            const bil::Operation& operation = code.Operations[index];
            const std::uint32_t count = bil::operandCount(operation);
            std::array<bil::Value, bil::MaxOperandCount> operands{};
            for (std::uint32_t i = 0; i < count; i++)
            {
                operands[i] = bil::Value{ moved[operation.Operands[i]] };
            }
            if (expanded(operation))
            {
                builder.setSource(operation.Source);
                moved[index] = expanderOf(operation)(builder, operation, std::span(operands).first(count)).Index;
                continue;
            }
            bil::Operation& copied = out.Operations.emplace_back(operation);
            for (std::uint32_t i = 0; i < count; i++)
            {
                copied.Operands[i] = operands[i].Index;
            }
            moved[index] = static_cast<std::uint32_t>(out.Operations.size() - 1);
        }
        return out;
    }
}
