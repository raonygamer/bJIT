#include "execute/FaultStack.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace bjit::execute
{
    Result<FaultStack> FaultStack::Create()
    {
        // Windows dispatches the exception on this stack. The guarantee is a minimum
        // for the thread's lifetime and leaves a larger existing guarantee intact.
        ULONG bytes = 64 * 1024;
        if (!SetThreadStackGuarantee(&bytes))
        {
            return Fail(ErrorCode::OutOfMemory, "cannot reserve stack for exception handling");
        }
        return FaultStack();
    }

    FaultStack::FaultStack(FaultStack&&) noexcept = default;
    FaultStack& FaultStack::operator=(FaultStack&&) noexcept = default;
    FaultStack::~FaultStack() = default;

    void FaultStack::Release() noexcept
    {
    }
}
