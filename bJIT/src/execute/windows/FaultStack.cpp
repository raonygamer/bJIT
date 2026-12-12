#include "execute/FaultStack.hpp"

namespace bjit::execute
{
    Result<FaultStack> FaultStack::Create()
    {
        return FaultStack();
    }

    FaultStack::FaultStack(FaultStack&&) noexcept = default;
    FaultStack& FaultStack::operator=(FaultStack&&) noexcept = default;
    FaultStack::~FaultStack() = default;

    void FaultStack::Release() noexcept
    {
    }
}
