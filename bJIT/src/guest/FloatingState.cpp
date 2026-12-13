#include <bjit/guest/FloatingState.hpp>

#include <immintrin.h>

#include <cstddef>
#include <cstring>

namespace bjit::guest
{
    namespace
    {
        /// The x87 state component of XSAVE's mask: the x87's registers, which MMX's are, its
        /// control, status and tag words. The XMM registers and MXCSR are component 1.
        constexpr unsigned long long X87Component = 1;
        /// Where XSAVE's header starts, after the legacy region.
        constexpr std::size_t HeaderOffset = 512;
    }

    /// Marks every x87 register empty without changing its contents or the control word.
#if defined(_MSC_VER) && !defined(__clang__)
    extern "C" void BJITEmptyMMX() noexcept;
#else
    static void BJITEmptyMMX() noexcept
    {
        _mm_empty();
    }
#endif

#if defined(__GNUC__) || defined(__clang__)
    [[gnu::target("xsave")]]
#endif
    void SaveFloatingState(FloatingState& state) noexcept
    {
        // XSAVE writes only the header's XSTATE_BV; XRSTOR faults unless the rest is zero.
        std::memset(state.Area.data() + HeaderOffset, 0, state.Area.size() - HeaderOffset);
        _xsave64(state.Area.data(), X87Component);
        BJITEmptyMMX();
    }

#if defined(__GNUC__) || defined(__clang__)
    [[gnu::target("xsave")]]
#endif
    void LoadFloatingState(const FloatingState& state) noexcept
    {
        _xrstor64(const_cast<std::uint8_t*>(state.Area.data()), X87Component);
    }

    void EmptyFloatingState() noexcept
    {
        BJITEmptyMMX();
    }
}
