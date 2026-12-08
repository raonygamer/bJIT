#include "execute/FaultStack.hpp"

namespace bjit
{
    Result<FaultStack> FaultStack::create()
    {
        return FaultStack();
    }

    FaultStack::FaultStack(FaultStack&&) noexcept = default;
    FaultStack& FaultStack::operator=(FaultStack&&) noexcept = default;
    FaultStack::~FaultStack() = default;

    void FaultStack::release() noexcept
    {
    }
}
