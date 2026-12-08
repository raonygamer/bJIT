#include "lift/i386/TitleLayout.hpp"

#include "execute/ThreadContext.hpp"

#include <cstddef>
#include <cstdlib>

namespace bjit::lift
{
    namespace
    {
        // A flag's home: bit in EFLAGS, as a bit of one of its bytes.
        bil::SlotHome flagHome(std::uint32_t bit)
        {
            return { static_cast<std::uint32_t>(offsetof(ThreadContext, EFLAGS) + bit / 8), static_cast<std::uint8_t>(bit % 8) };
        }

        bil::StateLayout build()
        {
            using bil::Type;
            bil::StateLayout layout;
            constexpr const char* RegisterNameTable[] = { "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI" };
            for (std::uint32_t i = 0; i < 8; i++)
            {
                layout.add(RegisterNameTable[i], Type::I32, { static_cast<std::uint32_t>(offsetof(ThreadContext, GPR) + i * 4), 0 });
            }
            layout.add("CF", Type::I1, flagHome(0));
            layout.add("PF", Type::I1, flagHome(2));
            layout.add("AF", Type::I1, flagHome(4));
            layout.add("ZF", Type::I1, flagHome(6));
            layout.add("SF", Type::I1, flagHome(7));
            layout.add("DF", Type::I1, flagHome(10));
            layout.add("OF", Type::I1, flagHome(11));
            layout.add("KPCR", Type::I32, { offsetof(ThreadContext, KPCR), 0 });
            const std::uint32_t last = layout.add("Service", Type::I32, { offsetof(ThreadContext, Service), 0 });
            // The numbers in slots are the order they are added in.
            if (last != slots::Service)
            {
                std::abort();
            }
            return layout;
        }
    }

    const bil::StateLayout& titleLayout()
    {
        static const bil::StateLayout s_Layout = build();
        return s_Layout;
    }
}
