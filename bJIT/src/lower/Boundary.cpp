#include "lower/Boundary.hpp"

namespace bjit::lower
{
    Boundary boundary(const Host& host)
    {
        const std::vector<Location> homes(host.Homes.size(), Location::Home);
        const std::vector<Location> slots(host.Homes.size(), Location::Slot);
        return { .Entry = homes, .Within = slots, .Seen = homes, .Dispatched = slots };
    }
}
