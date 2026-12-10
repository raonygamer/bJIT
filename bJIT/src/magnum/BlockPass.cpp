#include "magnum/BlockPass.hpp"

namespace bjit::magnum
{
    void optimize(bil::Block& block, StackOperations stack)
    {
        // Expanded, the passes after follow the state operations a stack's are made of.
        if (stack == StackOperations::Expanded)
        {
            expandStackOperations(block);
        }
        forwardState(block);
        forwardMemory(block);
        // Without the reads forwarding left unused, which would keep the writes they read.
        eliminateDeadOperations(block);
        eliminateDeadState(block);
        // Without the flags' computations nothing reads, which simplify keeps from folding.
        eliminateDeadOperations(block);
        simplify(block);
        numberValues(block);
        eliminateDeadOperations(block);
    }
}
