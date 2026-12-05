#pragma once

#include <bjit/Error.hpp>

#include <asmjit/core.h>

#include <array>
#include <cstddef>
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
        // Host code that translated code runs, with the title's state in the context: the
        // hooks of the instruction at EIP, or the host functions bound there. Returns 0 to go
        // on in translated code, or else to leave for the dispatcher, which goes on at EIP.
        using HostRunner = std::uint32_t (*)(ThreadContext*);

        // titleBase is TitleSpace::base(), which is zero with identity addressing.
        static Result<ExecutionStubs> create(asmjit::JitRuntime& runtime, std::uintptr_t titleBase, HostRunner runHooks, HostRunner callHost);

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

        // Where a bound address's translation goes, with R15 holding the context, the title's
        // registers live and EIP stored: as the hook stub, but it then goes on at the EIP the
        // host functions left, through the indirect branch table, as a return does.
        void* callAddress() const noexcept
        {
            return m_Call;
        }

        // A part of the stubs' code, for profilers.
        struct Part
        {
            const char* Name;
            std::uintptr_t Start;
            std::size_t Size;
        };

        // The stubs' code, by part.
        std::array<Part, 5> parts() const noexcept;

    private:
        EnterFunction m_Enter = nullptr;
        void* m_Exit = nullptr;
        void* m_Miss = nullptr;
        void* m_Hook = nullptr;
        void* m_Call = nullptr;
        // Where the stubs' code ends.
        void* m_End = nullptr;
    };
}
