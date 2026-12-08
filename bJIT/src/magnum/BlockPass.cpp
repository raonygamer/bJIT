#include "magnum/BlockPass.hpp"

namespace bjit::magnum
{
    void optimize(bil::Block& block)
    {
        forwardState(block);
        simplify(block);
        eliminateDeadState(block);
        eliminateDeadOps(block);
    }
}
