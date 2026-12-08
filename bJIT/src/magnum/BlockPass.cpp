#include "magnum/BlockPass.hpp"

namespace bjit::magnum
{
    void optimize(bil::Block& block)
    {
        forwardState(block);
        forwardMemory(block);
        eliminateDeadState(block);
        // Without the flags' computations nothing reads, which simplify keeps from folding.
        eliminateDeadOps(block);
        simplify(block);
        numberValues(block);
        eliminateDeadOps(block);
    }
}
