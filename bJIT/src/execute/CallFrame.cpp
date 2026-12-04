#include <bjit/HostCall.hpp>

namespace bjit
{
    namespace
    {
        // The return address is at the top of the stack; arguments follow it.
        constexpr std::uint32_t s_FirstArgumentOffset = 4;
    }

    CallFrame::CallFrame(std::span<std::uint32_t, 8> registers, ThreadID thread, CallingConvention convention) noexcept :
        m_Registers(registers),
        m_Thread(thread),
        m_Convention(convention)
    {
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

    void CallFrame::returns(std::uint32_t value) noexcept
    {
        m_Registers[static_cast<std::size_t>(Register::EAX)] = value;
    }

    void CallFrame::returns64(std::uint64_t value) noexcept
    {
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
