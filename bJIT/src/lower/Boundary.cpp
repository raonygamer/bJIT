#include "lower/Boundary.hpp"

#include <cstddef>

namespace bjit::lower
{
    namespace
    {
        Operand slotOf(const Host& host, const Home& home)
        {
            return memoryOperand(hostMemory(host.Context, static_cast<std::int32_t>(home.Offset), home.Size), Access::Read);
        }
    }

    Boundary boundary(const Host& host)
    {
        const std::vector<Location> homes(host.Homes.size(), Location::Home);
        const std::vector<Location> slots(host.Homes.size(), Location::Slot);
        return { .Entry = homes, .Within = slots, .Seen = homes, .Dispatched = slots, .Linked = homes };
    }

    void synchronize(Builder& out, const Host& host, std::span<const Location> from, std::span<const Location> to, std::uint32_t operation)
    {
        for (std::size_t i = 0; i < host.Homes.size(); i++)
        {
            if (from[i] == Location::Home && to[i] == Location::Slot)
            {
                out.copy(slotOf(host, host.Homes[i]), hostOperand(host.Homes[i].Register, Access::Read), operation);
            }
        }
        for (std::size_t i = host.Homes.size(); i-- > 0;)
        {
            if (from[i] == Location::Slot && to[i] == Location::Home)
            {
                out.copy(hostOperand(host.Homes[i].Register, Access::Write), slotOf(host, host.Homes[i]), operation);
            }
        }
    }
}
