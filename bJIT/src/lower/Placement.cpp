#include "lower/Placement.hpp"

#include <numeric>

namespace bjit::lower
{
    Placement place(const Block& block)
    {
        Placement placement{ .Slot = std::vector<std::uint32_t>(block.Registers.size()), .SlotCount = static_cast<std::uint32_t>(block.Registers.size()) };
        std::iota(placement.Slot.begin(), placement.Slot.end(), 0u);
        return placement;
    }
}
