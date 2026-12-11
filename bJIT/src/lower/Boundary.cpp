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

        // Whether the part is where to says, and has to be brought there otherwise.
        bool isAt(const Residence& held, std::size_t part, Location to)
        {
            return to == Location::Home ? held.Home[part] : held.Slot[part];
        }

        // The part is where to says, the copy made: and nowhere else, where the contract
        // has a part in one place.
        void arrive(const Boundary& edge, Residence& held, std::size_t part, Location to)
        {
            const bool home = to == Location::Home;
            const bool both = edge.Lazy;
            held.Home[part] = home || (both && held.Home[part]);
            held.Slot[part] = !home || (both && held.Slot[part]);
        }

    }

    Boundary boundary(const Host& host, bool resident, bool lazy)
    {
        Boundary edges;
        boundary(host, resident, lazy, edges);
        return edges;
    }

    void boundary(const Host& host, bool resident, bool lazy, Boundary& edges)
    {
        const std::size_t count = host.Homes.size();
        edges.Entry.assign(count, Location::Home);
        edges.Within.assign(count, Location::Slot);
        edges.Seen.assign(count, Location::Home);
        edges.Dispatched.assign(count, Location::Slot);
        edges.Changed.assign(count, false);
        edges.Linked.assign(count, Location::Home);
        edges.Lazy = lazy;
        for (std::size_t i = 0; i < count; i++)
        {
            const HostRegister reg = host.Homes[i].Register;
            // The registers that hold values: a control register's part stays where the
            // code that runs needs it.
            if (resident && (reg.Class == RegisterClass::General || reg.Class == RegisterClass::Vector))
            {
                edges.Within[i] = Location::Home;
            }
            edges.Changed[i] = host.Clobbered(reg);
        }
    }

    std::optional<HostRegister> residentOf(const Host& host, std::span<const Location> at, std::uint32_t offset, std::uint32_t size)
    {
        for (std::size_t i = 0; i < host.Homes.size(); i++)
        {
            const Home& home = host.Homes[i];
            if (at[i] == Location::Home && home.Offset == offset && home.Size == size)
            {
                return home.Register;
            }
        }
        return std::nullopt;
    }

    Residence entered(const Boundary& edge)
    {
        Residence held{ .Home = std::vector<bool>(edge.Entry.size(), false), .Slot = std::vector<bool>(edge.Entry.size(), false) };
        for (std::size_t i = 0; i < edge.Entry.size(); i++)
        {
            held.Home[i] = edge.Entry[i] == Location::Home;
            held.Slot[i] = edge.Entry[i] == Location::Slot;
        }
        return held;
    }

    void bring(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::size_t part, Location to, std::uint32_t operation)
    {
        if (isAt(held, part, to))
        {
            return;
        }
        const Home& home = host.Homes[part];
        if (to == Location::Slot)
        {
            out.copy(slotOf(host, home), hostOperand(home.Register, Access::Read), operation);
        }
        else
        {
            out.copy(hostOperand(home.Register, Access::Write), slotOf(host, home), operation);
        }
        arrive(edge, held, part, to);
    }

    void bring(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::span<const Location> to, std::uint32_t operation)
    {
        for (std::size_t i = 0; i < host.Homes.size(); i++)
        {
            if (to[i] == Location::Slot)
            {
                bring(out, host, edge, held, i, Location::Slot, operation);
            }
        }
        for (std::size_t i = host.Homes.size(); i-- > 0;)
        {
            if (to[i] == Location::Home)
            {
                bring(out, host, edge, held, i, Location::Home, operation);
            }
        }
    }

    void settle(Builder& out, const Host& host, const Boundary& edge, Residence& held, std::uint32_t operation)
    {
        if (!edge.Lazy)
        {
            bring(out, host, edge, held, edge.Within, operation);
        }
    }
}
