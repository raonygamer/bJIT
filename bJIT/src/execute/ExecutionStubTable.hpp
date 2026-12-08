#pragma once

#include <bjit/Error.hpp>

#include <asmjit/core.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace bjit
{
    struct ThreadContext;

    // The host code that switches between bJIT and translated code, for the host's processor:
    // amd64/ExecutionStubTable.cpp or aarch64/ExecutionStubTable.cpp, which say which registers hold what.
    //
    // enter saves the host's callee-saved state, loads the title's registers and flags from
    // the context into the registers translated code keeps them in, with the context, the
    // title's base and what translated code marks its writes with, and jumps to its Target.
    // Translated code leaves through exit, which stores the title's registers and flags
    // back, restores the host state and returns from enter. Neither touches the title's
    // stack.
    //
    // The host's stack pointer stays the host's: translated code runs below enter's frame,
    // and a title call is a host call, so that its return is a host return, which the
    // processor predicts. Each return frame holds the host code that goes on after a call; a
    // return lands there, with the title address it returned to in a register, which that
    // code checks. Below enter's frame lies the sentinel, a frame for returns with no host
    // call to return to, which looks that address up in the indirect branch table and stays
    // in place. Frames left by title code that does not return, such as a longjmp, are
    // dropped whenever a stub finds them past StackLimit, and whenever the title leaves for
    // the dispatcher.
    class ExecutionStubTable
    {
    public:
        using EnterFunction = void (*)(ThreadContext*);
        // Host code that translated code runs, with the title's state in the context: the
        // hooks of the instruction at EIP, or the host functions bound there. Returns 0 to go
        // on in translated code, or else to leave for the dispatcher, which goes on at EIP.
        using HostRunner = std::uint32_t (*)(ThreadContext*);

        // titleBase is TitleSpace::base(), which is zero with identity addressing.
        static Result<ExecutionStubTable> create(asmjit::JitRuntime& runtime, std::uintptr_t titleBase, HostRunner runHooks, HostRunner callHost);

        void enter(ThreadContext& context) const
        {
            m_Enter(&context);
        }

        // Translated code jumps here with the title's state live and EIP already stored.
        void* exitAddress() const noexcept
        {
            return m_Exit;
        }

        // Where indirect branches go when the target is not in the table: see BlockLinker.
        void* missAddress() const noexcept
        {
            return m_Miss;
        }

        // Where a hooked instruction's translation goes first, with the title's registers live and EIP, HookNext and HookResume stored. It stores the
        // title's state in the context, runs the hooks below the return frames, loads the
        // state back and goes on at HookResume, or leaves as exit does.
        void* hookAddress() const noexcept
        {
            return m_Hook;
        }

        // Where a bound address's translation goes, with the title's registers live and EIP stored: as the hook stub, but it then returns to the EIP the
        // host functions left, as the title's return does.
        void* callAddress() const noexcept
        {
            return m_Call;
        }

        // Where lowered code calls a host function, with the title's registers and floating
        // state live and its flags kept elsewhere: R11 holds the function and R14 its
        // argument, which it is called with after the context. It keeps the title's
        // registers and floating state, not the flags or R13, and returns to the caller.
        // amd64's only, null elsewhere; see lower/amd64/InstructionLowering.hpp.
        void* helperAddress() const noexcept
        {
            return m_Helper;
        }

        // A part of the stubs' code, for profilers.
        struct Part
        {
            const char* Name;
            std::uintptr_t Start;
            std::size_t Size;
        };

        // The stubs' code, by part.
        // Parts a host has no stub for are empty.
        std::array<Part, 7> parts() const noexcept;

    private:
        EnterFunction m_Enter = nullptr;
        void* m_Exit = nullptr;
        void* m_Miss = nullptr;
        void* m_Hook = nullptr;
        void* m_Call = nullptr;
        void* m_Helper = nullptr;
        void* m_Sentinel = nullptr;
        // Where the stubs' code ends.
        void* m_End = nullptr;
    };
}
