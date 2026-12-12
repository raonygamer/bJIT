#include <bjit/HookManager.hpp>

namespace bjit
{
    InstructionContext::InstructionContext(guest::Address address, guest::Address next, std::span<std::uint32_t, 8> registers, std::uint32_t& flags, std::span<XMMRegister, 8> xmm, ThreadID thread, GuestCaller* caller) noexcept :
        m_Address(address),
        m_Next(next),
        m_Registers(registers),
        m_Flags(flags),
        m_XMM(xmm),
        m_Thread(thread),
        m_Caller(caller)
    {
    }

    std::uint32_t InstructionContext::stackValue(std::uint32_t index) const noexcept
    {
        return guest::Load<std::uint32_t>(m_Registers[static_cast<std::size_t>(Register::ESP)] + index * 4);
    }

    GuestCallResult InstructionContext::call(guest::Address function, std::span<const std::uint32_t> arguments)
    {
        if (!m_Caller || m_Ended)
        {
            return { GuestCallStatus::Stopped, 0, 0 };
        }
        const GuestCallResult result = m_Caller->call(function, arguments);
        m_Ended = result.Status != GuestCallStatus::Returned;
        return result;
    }
}
