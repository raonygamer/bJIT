#include <bjit/guest/HostCall.hpp>

namespace bjit::guest
{
    namespace
    {
        /// The offset of the first stack argument: the return address is at the top of the stack,
        /// and arguments follow it.
        constexpr std::uint32_t FirstArgumentOffset = 4;
    }

    CallFrame::CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, Caller* caller) noexcept :
        threadRegisters(registers),
        guestCaller(caller),
        threadID(thread),
        callingConvention(convention)
    {
    }

    CallFrame::CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, Caller* caller, Address function, const void* chain, std::uint32_t layer) noexcept :
        threadRegisters(registers),
        guestCaller(caller),
        boundAt(function),
        boundChain(chain),
        boundLayer(layer),
        threadID(thread),
        callingConvention(convention)
    {
    }

    CallResult CallFrame::CallOriginal()
    {
        if (!guestCaller || ended || boundAt == 0)
        {
            return { CallStatus::Stopped, 0, 0 };
        }
        const CallResult result = guestCaller->CallOriginal(*this);
        ended = result.Status != CallStatus::Returned;
        return result;
    }

    std::uint32_t CallFrame::GetArgument(std::uint32_t index) const noexcept
    {
        if (callingConvention == CallingConvention::Fastcall)
        {
            if (index == 0)
            {
                return threadRegisters[static_cast<std::size_t>(Register::ECX)];
            }
            if (index == 1)
            {
                return threadRegisters[static_cast<std::size_t>(Register::EDX)];
            }
            index -= 2;
        }
        return Load<std::uint32_t>(threadRegisters[static_cast<std::size_t>(Register::ESP)] + FirstArgumentOffset + index * 4);
    }

    CallResult CallFrame::Call(Address function, std::span<const std::uint32_t> arguments)
    {
        if (!guestCaller || ended)
        {
            return { CallStatus::Stopped, 0, 0 };
        }
        const CallResult result = guestCaller->Call(function, arguments);
        ended = result.Status != CallStatus::Returned;
        return result;
    }

    void CallFrame::SetResult(std::uint32_t value) noexcept
    {
        if (ended)
        {
            return;
        }
        threadRegisters[static_cast<std::size_t>(Register::EAX)] = value;
    }

    void CallFrame::SetResult64(std::uint64_t value) noexcept
    {
        if (ended)
        {
            return;
        }
        threadRegisters[static_cast<std::size_t>(Register::EAX)] = static_cast<std::uint32_t>(value);
        threadRegisters[static_cast<std::size_t>(Register::EDX)] = static_cast<std::uint32_t>(value >> 32);
    }

    std::uint32_t& CallFrame::GetRegister(Register reg) noexcept
    {
        return threadRegisters[static_cast<std::size_t>(reg)];
    }

    Address CallFrame::GetReturnAddress() const noexcept
    {
        return Load<Address>(threadRegisters[static_cast<std::size_t>(Register::ESP)]);
    }
}
