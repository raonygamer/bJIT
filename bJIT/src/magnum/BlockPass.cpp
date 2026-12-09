#include "magnum/BlockPass.hpp"

namespace bjit::magnum
{
    void optimize(bil::Block& block)
    {
        forwardState(block);
        forwardMemory(block);
        // Without the reads forwarding left unused, which would keep the writes they read.
        eliminateDeadOps(block);
        eliminateDeadState(block);
        // Without the flags' computations nothing reads, which simplify keeps from folding.
        eliminateDeadOps(block);
        simplify(block);
        numberValues(block);
        eliminateDeadOps(block);
    }
}
