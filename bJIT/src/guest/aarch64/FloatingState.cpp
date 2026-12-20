#include <bjit/guest/FloatingState.hpp>

namespace bjit::guest
{
    // AAPCS64 host functions have no x87 unit to relinquish. StubTable already
    // preserves the translated values across these calls.
    void SaveFloatingState(FloatingState&) noexcept
    {
    }

    void LoadFloatingState(const FloatingState&) noexcept
    {
    }

    void EmptyFloatingState() noexcept
    {
    }
}
