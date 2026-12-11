#include "lower/Boundary.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>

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
            const bool both = edge.Lazy && !edge.Moved[part];
            held.Home[part] = home || (both && held.Home[part]);
            held.Slot[part] = !home || (both && held.Slot[part]);
        }

    }

    bool namesStack(const bil::Operation& operation, const bil::SlotArray& stack)
    {
        const auto named = static_cast<std::uint32_t>(operation.Immediate);
        if (operation.Code == bil::Opcode::GetState || operation.Code == bil::Opcode::SetState)
        {
            return named == stack.Top || named == stack.Held || (named >= stack.First && named - stack.First < stack.Length);
        }
        // The operations on an array name it by its first slot.
        constexpr bil::Opcode OfArray[] = { bil::Opcode::GetStateAt, bil::Opcode::SetStateAt, bil::Opcode::GetStateFromTop, bil::Opcode::SetStateFromTop, bil::Opcode::PushState, bil::Opcode::PopState, bil::Opcode::HoldState };
        return std::ranges::find(OfArray, operation.Code) != std::end(OfArray) && named == stack.First;
    }

    const bil::SlotArray* stackOf(const bil::Block& code, const Host& host)
    {
        const auto home = std::ranges::find(host.Homes, RegisterClass::FloatStack, [](const Home& part)
        {
            return part.Register.Class;
        });
        if (home == host.Homes.end())
        {
            return nullptr;
        }
        const bil::SlotArray* stack = nullptr;
        for (const bil::SlotArray& array : code.Layout->arrays())
        {
            if (array.isStack() && code.Layout->slot(array.First).Home.Offset == home->Offset)
            {
                stack = &array;
            }
        }
        return stack;
    }

    Boundary boundary(const Host& host, bool resident, bool lazy, StackResidence stack)
    {
        const std::size_t count = host.Homes.size();
        std::vector<Location> edges(count, Location::Home);
        std::vector<Location> dispatched(count, Location::Slot);
        std::vector<Location> within = dispatched;
        std::vector<bool> changed(count, false);
        std::vector<bool> moved(count, false);
        for (std::size_t i = 0; i < count; i++)
        {
            const HostRegister reg = host.Homes[i].Register;
            // The registers that hold values: a control register's part stays where the
            // code that runs needs it.
            if (resident && (reg.Class == RegisterClass::General || reg.Class == RegisterClass::Vector))
            {
                within[i] = Location::Home;
            }
            changed[i] = host.Clobbered(reg);
            // The guest's stack: in the context at every edge where the stubs do not
            // carry it, and in the host's through a block only where the block leaves
            // it alone or computes on it in place. Where they carry it, the stubs' exits
            // store it themselves: through the dispatcher too, it is where they carry it.
            if (reg.Class == RegisterClass::FloatStack)
            {
                edges[i] = stack == StackResidence::Context ? Location::Slot : Location::Home;
                dispatched[i] = edges[i];
                within[i] = stack == StackResidence::Passed || stack == StackResidence::Resident ? Location::Home : Location::Slot;
                moved[i] = stack != StackResidence::Context;
            }
        }
        return { .Entry = edges, .Within = within, .Seen = edges, .Dispatched = dispatched, .Changed = changed, .Linked = edges, .Lazy = lazy, .Moved = moved };
    }

    bool touchesStack(const bil::Block& code, const Host& host)
    {
        const bool carried = std::ranges::any_of(host.Homes, [](const Home& part)
        {
            return part.Register.Class == RegisterClass::FloatStack;
        });
        if (!carried)
        {
            return false;
        }
        const bil::SlotArray* stack = stackOf(code, host);
        for (const bil::Operation& operation : code.Operations)
        {
            if (classOf(operation.DataType) == RegisterClass::Float || (stack != nullptr && namesStack(operation, *stack)))
            {
                return true;
            }
        }
        return false;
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
            return;
        }
        for (std::size_t part = 0; part < host.Homes.size(); part++)
        {
            if (edge.Moved[part])
            {
                bring(out, host, edge, held, part, edge.Within[part], operation);
            }
        }
    }
}
