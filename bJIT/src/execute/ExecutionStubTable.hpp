#pragma once

#include "execute/StackThunks.hpp"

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
    // enter saves the host's callee-saved state, loads the guest's registers and flags from
    // the context into the registers translated code keeps them in, with the context, the
    // guest's base and what translated code marks its writes with, and jumps to its Target.
    // Translated code leaves through exit, which stores the guest's registers and flags
    // back, restores the host state and returns from enter. Neither touches the guest's
    // stack.
    //
    // The host's stack pointer stays the host's: translated code runs below enter's frame,
    // and a guest call is a host call, so that its return is a host return, which the
    // processor predicts. Each return frame holds the host code that goes on after a call; a
    // return lands there, with the guest address it returned to in a register, which that
    // code checks. Below enter's frame lies the sentinel, a frame for returns with no host
    // call to return to, which looks that address up in the indirect branch table and stays
    // in place. Frames left by guest code that does not return, such as a longjmp, are
    // dropped whenever a stub finds them past StackLimit, and whenever the guest leaves for
    // the dispatcher.
    //
    // On amd64, enter's frame ends at a 16-byte boundary of the host's stack, and the
    // sentinel is 8 bytes below it: code entered with only the sentinel under it finds the
    // stack as a function does after its call. Lowered blocks, which push no return
    // frames, are always entered so, and make their frames by it.
    //
    // Where the guest's flags are at the edges of the code the stubs serve is the code's to
    // say: EdgeFlags.
    enum class EdgeFlags : std::uint8_t
    {
        // In the host's: the stubs load them from the context and store them to it. The
        // direct translators' code.
        Host,
        // The status flags, CF, PF, AF, ZF, SF and OF, in the host's, the others of EFLAGS
        // in the context throughout: enter loads them with the host's others clear, and
        // the stubs that take the guest to host code from a linked or an indirect exit
        // store them. A dispatched exit and a hook have the code store them itself, and
        // leave the host's flags no one's. Lowered code.
        Status
    };

    class ExecutionStubTable
    {
    public:
        using EnterFunction = void (*)(ThreadContext*);
        // Host code that translated code runs, with the guest's state in the context: the
        // hooks of the instruction at EIP, or the host functions bound there. Returns 0 to go
        // on in translated code, or else to leave for the dispatcher, which goes on at EIP.
        using HostRunner = std::uint32_t (*)(ThreadContext*);

        // guestBase is GuestSpace::base(), which is zero with identity addressing.
        static Result<ExecutionStubTable> create(asmjit::JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost, EdgeFlags flags = EdgeFlags::Host);

        void enter(ThreadContext& context) const
        {
            m_Enter(&context);
        }

        // Translated code jumps here with the guest's state live and EIP already stored.
        void* exitAddress() const noexcept
        {
            return m_Exit;
        }

        // With EdgeFlags::Status: as exitAddress, but with the status flags still in the
        // host's, which it stores into the context's EFLAGS first, its other bits kept.
        // Null otherwise.
        void* exitStatusAddress() const noexcept
        {
            return m_ExitStatus;
        }

        // Where indirect branches go when the target is not in the table: see BlockLinker.
        void* missAddress() const noexcept
        {
            return m_Miss;
        }

        // Where a hooked instruction's translation goes first, with the guest's registers live and EIP, HookNext and HookResume stored. It stores the
        // guest's state in the context, runs the hooks below the return frames, loads the
        // state back and goes on at HookResume, or leaves as exit does.
        void* hookAddress() const noexcept
        {
            return m_Hook;
        }

        // Where a bound address's translation goes, with the guest's registers live and EIP stored: as the hook stub, but it then returns to the EIP the
        // host functions left, as the guest's return does.
        void* callAddress() const noexcept
        {
            return m_Call;
        }

        // Where code goes that has left the guest's state in the context, with EIP where it
        // goes on: the host's state is put back as enter found it, whatever the code left
        // on the host's stack, and enter returns. The host's control values are loaded
        // already.
        void* leaveAddress() const noexcept
        {
            return m_Leave;
        }

        // Code that calls the thunks, with the context where the stubs keep it, moves the
        // top entries of the guest's floating-point stack between the context and the
        // host's own, and uses the host's stack below the caller's.
        //
        // Store of depth takes the host's stack as holding that many of the guest's top
        // entries, ST(i) entry i, and the context the others, its FPUTop the guest's top
        // plus depth, see ThreadContext::FPR: it pops them into the context and leaves the
        // guest's whole there. Load of depth does the other way, from the guest's whole in
        // the context and the host's stack empty. Neither touches FPUStatus. Exit of depth
        // is exitAddress, and ExitStatus exitStatusAddress, for code whose host stack
        // holds that many: by Store, and with ExitDepth told, for the dispatcher to link
        // the exit to the block entered with them.
        const StackThunks& stackThunks() const noexcept
        {
            return m_Stack;
        }

        // The host's floating-point state as FXSAVE writes it, on hosts that have one: the
        // x87's control, status and tag words, its last instruction's addresses and its
        // registers, with the SSE state. Nothing need be in it before.
        struct alignas(16) StackImage
        {
            std::array<std::uint8_t, 512> Bytes;
        };

        // Sets the host's floating-point state aside in image, with the stack left empty and
        // the control word as it was, for host code that may use it; restoreStack puts it
        // back. false, and image untouched, on hosts without one. For the direct
        // translators' code, which keeps the guest's stack in the host's throughout.
        bool setAsideStack(StackImage& image) const
        {
            if (m_SetAsideStack == nullptr)
            {
                return false;
            }
            m_SetAsideStack(&image);
            return true;
        }

        void restoreStack(StackImage& image) const
        {
            if (m_RestoreStack != nullptr)
            {
                m_RestoreStack(&image);
            }
        }

        // A part of the stubs' code, for profilers.
        struct Part
        {
            const char* Name;
            std::uintptr_t Start;
            std::size_t Size;
        };

        // The stubs' code, by part.
        std::array<Part, 12> parts() const noexcept;

    private:
        using ImageFunction = void (*)(StackImage*);

        EnterFunction m_Enter = nullptr;
        ImageFunction m_SetAsideStack = nullptr;
        ImageFunction m_RestoreStack = nullptr;
        void* m_Exit = nullptr;
        void* m_ExitStatus = nullptr;
        void* m_Miss = nullptr;
        void* m_Hook = nullptr;
        void* m_Call = nullptr;
        void* m_Leave = nullptr;
        void* m_Sentinel = nullptr;
        StackThunks m_Stack;
        // Where the stubs' code ends.
        void* m_End = nullptr;
    };
}
