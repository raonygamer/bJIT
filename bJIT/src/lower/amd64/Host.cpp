#include "lower/amd64/Host.hpp"

#include "execute/ThreadContext.hpp"

#include <array>
#include <cstddef>

namespace bjit::lower::amd64
{
    namespace
    {
        constexpr std::size_t GuestRegisterCount = 8;
        // ESP's number among the guest's registers.
        constexpr std::size_t ESP = 4;

        // What the execution stubs carry, see amd64/ExecutionStubTable.cpp: EFLAGS in
        // RFLAGS, first, as storing the rest leaves the flags and so does loading it; the
        // guest's registers in the host's of the same numbers, but ESP; XMM0 to XMM7; and
        // the guest's MXCSR and x87 control word in the host's.
        constexpr std::array<Home, 1 + GuestRegisterCount + 8 + 2> makeHomes() noexcept
        {
            std::array<Home, 1 + GuestRegisterCount + 8 + 2> homes{};
            std::size_t count = 0;
            // With EFLAGSHigh, the quadword that the flags are pushed and popped as.
            homes[count++] = { Flags, offsetof(ThreadContext, EFLAGS), 8 };
            for (std::size_t i = 0; i < GuestRegisterCount; i++)
            {
                const HostRegister reg = i == ESP ? StackPointer : HostRegister{ RegisterClass::General, static_cast<std::uint8_t>(i) };
                homes[count++] = { reg, static_cast<std::uint32_t>(offsetof(ThreadContext, GPR) + i * 4), 4 };
            }
            for (std::size_t i = 0; i < 8; i++)
            {
                homes[count++] = { { RegisterClass::Vector, static_cast<std::uint8_t>(i) }, static_cast<std::uint32_t>(offsetof(ThreadContext, XMM) + i * 16), 16 };
            }
            homes[count++] = { VectorControl, offsetof(ThreadContext, MXCSR), 4 };
            homes[count++] = { FloatControl, offsetof(ThreadContext, FPUControl), 2 };
            return homes;
        }

        constexpr auto HomeTable = makeHomes();

        constexpr std::array<std::string_view, 16> GeneralNameTable = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
        constexpr std::array<std::string_view, 16> VectorNameTable = { "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15" };
        constexpr std::array<std::string_view, 8> FloatNameTable = { "st0", "st1", "st2", "st3", "st4", "st5", "st6", "st7" };
        constexpr std::array<std::string_view, 1> FlagsNameTable = { "rflags" };
        constexpr std::array<std::string_view, 1> VectorControlNameTable = { "mxcsr" };
        constexpr std::array<std::string_view, 1> FloatControlNameTable = { "fcw" };

        // In RegisterClass's order.
        constexpr std::array<std::span<const std::string_view>, RegisterClassCount> NameTable = {
            std::span<const std::string_view>(GeneralNameTable),
            std::span<const std::string_view>(VectorNameTable),
            std::span<const std::string_view>(FloatNameTable),
            std::span<const std::string_view>(FlagsNameTable),
            std::span<const std::string_view>(VectorControlNameTable),
            std::span<const std::string_view>(FloatControlNameTable)
        };

        std::string_view registerName(HostRegister reg)
        {
            const std::span<const std::string_view> names = NameTable[static_cast<std::size_t>(reg.Class)];
            return reg.Number < names.size() ? names[reg.Number] : std::string_view("unknown");
        }

        constexpr Host Description{
            .Name = "amd64",
            .Context = Context,
            .Homes = HomeTable,
            .VectorControl = { VectorControl, offsetof(ThreadContext, HostMXCSR), 4 },
            .FloatControl = { FloatControl, offsetof(ThreadContext, HostFPUControl), 2 },
            .RegisterName = &registerName
        };
    }

    const Host& host() noexcept
    {
        return Description;
    }
}
