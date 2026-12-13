#include <bjit/hook/Manager.hpp>

namespace bjit::hook
{
    InstructionContext::InstructionContext(guest::Address hookedAddress, guest::Address nextInstruction, std::span<std::uint32_t, 8> threadRegisters, std::uint32_t& threadFlags, std::span<guest::XMMRegister, 8> threadXMM, guest::ThreadID threadID, guest::Caller* threadCaller, std::uint16_t control) noexcept :
        address(hookedAddress),
        next(nextInstruction),
        registers(threadRegisters),
        flags(threadFlags),
        xmm(threadXMM),
        thread(threadID),
        caller(threadCaller),
        fpuControl(control)
    {
    }

    std::uint32_t InstructionContext::GetStackValue(std::uint32_t index) const noexcept
    {
        return guest::Load<std::uint32_t>(registers[static_cast<std::size_t>(guest::Register::ESP)] + index * 4);
    }

    guest::CallResult InstructionContext::Call(guest::Address function, std::span<const std::uint32_t> arguments)
    {
        if (!caller || ended)
        {
            return { guest::CallStatus::Stopped, 0, 0 };
        }
        const guest::CallResult result = caller->Call(function, arguments);
        ended = result.Status != guest::CallStatus::Returned;
        return result;
    }
}
