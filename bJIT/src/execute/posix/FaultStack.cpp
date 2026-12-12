#include "execute/FaultStack.hpp"

#include <csignal>
#include <cstdlib>
#include <utility>

namespace bjit::execute
{
    namespace
    {
        /// The signal stack's size, in bytes.
        constexpr std::size_t StackSize = 64 * 1024;
    }

    Result<FaultStack> FaultStack::Create()
    {
        FaultStack stack;
        stack.stack = std::malloc(StackSize);
        if (!stack.stack)
        {
            return fail(ErrorCode::OutOfMemory, "cannot allocate the signal stack");
        }
        stack_t alternate{};
        alternate.ss_sp = stack.stack;
        alternate.ss_size = StackSize;
        if (sigaltstack(&alternate, nullptr) != 0)
        {
            return fail(ErrorCode::OutOfMemory, "cannot install the signal stack");
        }
        return stack;
    }

    FaultStack::FaultStack(FaultStack&& other) noexcept :
        stack(std::exchange(other.stack, nullptr))
    {
    }

    FaultStack& FaultStack::operator=(FaultStack&& other) noexcept
    {
        if (this != &other)
        {
            Release();
            stack = std::exchange(other.stack, nullptr);
        }
        return *this;
    }

    FaultStack::~FaultStack()
    {
        Release();
    }

    // Must run on the thread that created the stack.
    void FaultStack::Release() noexcept
    {
        if (!stack)
        {
            return;
        }
        stack_t disabled{};
        disabled.ss_flags = SS_DISABLE;
        sigaltstack(&disabled, nullptr);
        std::free(stack);
        stack = nullptr;
    }
}
