#pragma once

#include <bjit/Error.hpp>

#include <asmjit/core.h>

#include <cstdint>

namespace bjit
{
    struct ThreadContext;

    // The host code that switches between bJIT and translated code.
    //
    // enter saves the host's callee-saved state, loads the title's registers from the
    // context and jumps to its Target, with R15 holding the context and R9 and R10 what
    // translated code marks its writes with, see WriteMarks.hpp. With based addressing,
    // R12 holds the title's base and RSP the title's ESP plus that base. Translated code
    // leaves through exit, which stores the title's registers back, restores the host state
    // and returns from enter. Neither touches the title's stack.
    class ExecutionStubs
    {
    public:
        using EnterFunction = void (*)(ThreadContext*);
        // Runs the hooks of the instruction at the context's EIP, with the title's state in
        // the context. Returns 0 to go on at HookResume, or else to leave for the
        // dispatcher, which goes on at EIP.
        using HookRunner = std::uint32_t (*)(ThreadContext*);

        // titleBase is TitleSpace::base(), which is zero with identity addressing.
        static Result<ExecutionStubs> create(asmjit::JitRuntime& runtime, std::uintptr_t titleBase, HookRunner runHooks);

        void enter(ThreadContext& context) const
        {
            m_Enter(&context);
        }

        // Translated code jumps here with R15 holding the context and EIP already stored.
        void* exitAddress() const noexcept
        {
            return m_Exit;
        }

        // Where indirect branches go when the target is not in the table: see BlockLinker.
        void* missAddress() const noexcept
        {
            return m_Miss;
        }

        // Where a hooked instruction's translation goes first, with R15 holding the context,
        // the title's registers live and EIP, HookNext and HookResume stored. It stores the
        // title's state in the context, runs the hooks on the host's stack, loads the state
        // back and goes on at HookResume, or leaves as exit does.
        void* hookAddress() const noexcept
        {
            return m_Hook;
        }

    private:
        EnterFunction m_Enter = nullptr;
        void* m_Exit = nullptr;
        void* m_Miss = nullptr;
        void* m_Hook = nullptr;
    };
}
