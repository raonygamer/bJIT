#include <bjit/HostCall.hpp>

namespace bjit
{
    namespace
    {
        // The return address is at the top of the stack; arguments follow it.
        constexpr std::uint32_t s_FirstArgumentOffset = 4;
    }

    CallFrame::CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, TitleCaller* caller) noexcept :
        m_Registers(registers),
        m_Caller(caller),
        m_Thread(thread),
        m_Convention(convention)
    {
    }

    CallFrame::CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention, TitleCaller* caller, Address function, const void* chain, std::uint32_t layer) noexcept :
        m_Registers(registers),
        m_Caller(caller),
        m_Function(function),
        m_Chain(chain),
        m_Layer(layer),
        m_Thread(thread),
        m_Convention(convention)
    {
    }

    TitleCallResult CallFrame::callOriginal()
    {
        if (!m_Caller || m_Ended || m_Function == 0)
        {
            return { TitleCallStatus::Stopped, 0, 0 };
        }
        const TitleCallResult result = m_Caller->callOriginal(*this);
        m_Ended = result.Status != TitleCallStatus::Returned;
        return result;
    }

    std::uint32_t CallFrame::argument(std::uint32_t index) const noexcept
    {
        if (m_Convention == CallingConvention::Fastcall)
        {
            if (index == 0)
            {
                return m_Registers[static_cast<std::size_t>(Register::ECX)];
            }
            if (index == 1)
            {
                return m_Registers[static_cast<std::size_t>(Register::EDX)];
            }
            index -= 2;
        }
        return load<std::uint32_t>(m_Registers[static_cast<std::size_t>(Register::ESP)] + s_FirstArgumentOffset + index * 4);
    }

    TitleCallResult CallFrame::call(Address function, std::span<const std::uint32_t> arguments)
    {
        if (!m_Caller || m_Ended)
        {
            return { TitleCallStatus::Stopped, 0, 0 };
        }
        const TitleCallResult result = m_Caller->callTitle(function, arguments);
        m_Ended = result.Status != TitleCallStatus::Returned;
        return result;
    }

    void CallFrame::returns(std::uint32_t value) noexcept
    {
        if (m_Ended)
        {
            return;
        }
        m_Registers[static_cast<std::size_t>(Register::EAX)] = value;
    }

    void CallFrame::returns64(std::uint64_t value) noexcept
    {
        if (m_Ended)
        {
            return;
        }
        m_Registers[static_cast<std::size_t>(Register::EAX)] = static_cast<std::uint32_t>(value);
        m_Registers[static_cast<std::size_t>(Register::EDX)] = static_cast<std::uint32_t>(value >> 32);
    }

    std::uint32_t& CallFrame::registerValue(Register reg) noexcept
    {
        return m_Registers[static_cast<std::size_t>(reg)];
    }

    Address CallFrame::returnAddress() const noexcept
    {
        return load<Address>(m_Registers[static_cast<std::size_t>(Register::ESP)]);
    }
}
