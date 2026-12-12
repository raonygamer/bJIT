#include "execute/FaultStack.hpp"

#include <csignal>
#include <cstdlib>
#include <utility>

namespace bjit
{
    namespace
    {
        constexpr std::size_t s_StackSize = 64 * 1024;
    }

    Result<FaultStack> FaultStack::create()
    {
        FaultStack stack;
        stack.m_Stack = std::malloc(s_StackSize);
        if (!stack.m_Stack)
        {
            return fail(ErrorCode::OutOfMemory, "cannot allocate the signal stack");
        }
        stack_t alternate{};
        alternate.ss_sp = stack.m_Stack;
        alternate.ss_size = s_StackSize;
        if (sigaltstack(&alternate, nullptr) != 0)
        {
            return fail(ErrorCode::OutOfMemory, "cannot install the signal stack");
        }
        return stack;
    }

    FaultStack::FaultStack(FaultStack&& other) noexcept :
        m_Stack(std::exchange(other.m_Stack, nullptr))
    {
    }

    FaultStack& FaultStack::operator=(FaultStack&& other) noexcept
    {
        if (this != &other)
        {
            release();
            m_Stack = std::exchange(other.m_Stack, nullptr);
        }
        return *this;
    }

    FaultStack::~FaultStack()
    {
        release();
    }

    // Must run on the thread that created the stack.
    void FaultStack::release() noexcept
    {
        if (!m_Stack)
        {
            return;
        }
        stack_t disabled{};
        disabled.ss_flags = SS_DISABLE;
        sigaltstack(&disabled, nullptr);
        std::free(m_Stack);
        m_Stack = nullptr;
    }
}
