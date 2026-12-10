#include "lift/i386/GuestLayout.hpp"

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

        // A condition bit's home: bit in the x87 status word.
        bil::SlotHome statusHome(std::uint32_t bit)
        {
            return { static_cast<std::uint32_t>(offsetof(ThreadContext, FPUStatus) + bit / 8), static_cast<std::uint8_t>(bit % 8) };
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
            layout.add("Service", Type::I32, { offsetof(ThreadContext, Service), 0 });
            layout.add("FPUTop", Type::I32, { offsetof(ThreadContext, FPUTop), 0 });
            layout.add("C0", Type::I1, statusHome(8));
            layout.add("C1", Type::I1, statusHome(9));
            layout.add("C2", Type::I1, statusHome(10));
            layout.add("C3", Type::I1, statusHome(14));
            layout.add("FPUControl", Type::I16, { offsetof(ThreadContext, FPUControl), 0 });
            layout.add("MXCSR", Type::I32, { offsetof(ThreadContext, MXCSR), 0 });
            layout.addArray("FPR", Type::F80, 8, offsetof(ThreadContext, FPR), 16);
            layout.addArray("XMM", Type::V128, 8, offsetof(ThreadContext, XMM), 16);
            const std::uint32_t mm = layout.addArray("MM", Type::I64, 8, offsetof(ThreadContext, MM), 8);
            const std::uint32_t last = layout.add("FPUTags", Type::I8, { offsetof(ThreadContext, FPUTags), 0 });
            // The numbers in slots are the order they are added in.
            if (mm != slots::MM || last != slots::FPUTags)
            {
                std::abort();
            }
            // The x87's registers are a stack: ST(i) is the entry i from its top.
            layout.makeStack(slots::FPR, slots::FPUTop, slots::FPUTags);
            return layout;
        }
    }

    const bil::StateLayout& guestLayout()
    {
        static const bil::StateLayout s_Layout = build();
        return s_Layout;
    }
}
