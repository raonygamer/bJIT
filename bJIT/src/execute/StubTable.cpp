#include "execute/StubTable.hpp"

namespace bjit::execute
{
    std::array<StubTable::Part, 6> StubTable::GetParts() const noexcept
    {
        // In the order create places them.
        const auto part = [](const char* name, const void* start, const void* end)
        {
            const auto from = reinterpret_cast<std::uintptr_t>(start);
            return Part{ name, from, reinterpret_cast<std::uintptr_t>(end) - from };
        };
        // The A64 direct miss is an alternate entry to the exit stub.
#if defined(__aarch64__)
        const auto exitStart = directMiss;
#else
        const auto exitStart = exit;
#endif
        return {
            part("bjit_enter", reinterpret_cast<const void*>(enter), sentinel),
            part("bjit_sentinel", sentinel, exitStart),
            part("bjit_exit", exitStart, miss),
            part("bjit_indirect_miss", miss, hook),
            part("bjit_hook_stub", hook, calls[0]),
            part("bjit_call_stubs", calls[0], codeEnd),
        };
    }
}
