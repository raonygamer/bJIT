#include <bjit/HookManager.hpp>

namespace bjit
{
    InstructionContext::InstructionContext(guest::Address address, guest::Address next, std::span<std::uint32_t, 8> registers, std::uint32_t& flags, std::span<XMMRegister, 8> xmm, guest::ThreadID thread, guest::Caller* caller) noexcept :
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
        return guest::Load<std::uint32_t>(m_Registers[static_cast<std::size_t>(guest::Register::ESP)] + index * 4);
    }

    guest::CallResult InstructionContext::call(guest::Address function, std::span<const std::uint32_t> arguments)
    {
        if (!m_Caller || m_Ended)
        {
            return { guest::CallStatus::Stopped, 0, 0 };
        }
        const guest::CallResult result = m_Caller->Call(function, arguments);
        m_Ended = result.Status != guest::CallStatus::Returned;
        return result;
    }
}
