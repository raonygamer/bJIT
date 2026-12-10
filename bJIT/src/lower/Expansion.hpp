#pragma once

#include "bil/Block.hpp"

#include <bjit/Execution.hpp>

#include <optional>

// The expand pass, docs/semantics.md section 7: an operation a host cannot execute whole is
// rewritten into simpler bIL before its block is covered, for that host alone. The
// interpreter, and coherence, keep the block as it was, so that each expansion is checked
// against the definition it expands.
namespace bjit::lower
{
    struct Host;

    // Whether an expansion exists for operation.
    bool expandable(const bil::Operation& operation) noexcept;

    // A copy of code with each operation the host's legality table expands, or with
    // LoweringExpansion::All each one that has an expansion, rewritten into what its
    // expansion makes. None where no operation is: the lowering takes code as it is.
    std::optional<bil::Block> expand(const bil::Block& code, const Host& host, LoweringExpansion expansion);
}
