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

    // And where the guest's floating-point stack is, on a host with one of its own.
    enum class EdgeStack : std::uint8_t
    {
        // Where the code keeps it, the same at every edge: the stubs leave the host's
        // alone. The direct translators' code, which has it in the host's throughout, and
        // lowered code that has it in the context.
        Kept,
        // In the host's at the code's edges, and outside the code where the context's
        // FloatStackHome says, which the stack thunks keep: enter and the call stub load it
        // where it is in the context, as the hook stub does after the hooks. Exit and the
        // hook and call stubs leave it in the host's, for the dispatcher to keep from host
        // code that may use the host's: see X87Use. Lowered code with
        // LoweringOptimization::Resident.
        Carried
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
        static Result<ExecutionStubTable> create(asmjit::JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost, EdgeFlags flags = EdgeFlags::Host, EdgeStack stack = EdgeStack::Kept);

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

        // Code that calls here, with the context where the stubs keep it, moves the guest's
        // floating-point stack between the context and the host's own, on hosts that have
        // one: null elsewhere. Both keep every register, the flags and the host's
        // floating-point control word, and use the host's stack below the caller's.
        //
        // storeStack takes the host's stack as the guest's, its top and its empty registers
        // the guest's: it writes FPR, FPUTop and FPUTags from it and leaves the host's
        // stack empty. loadStack takes the host's stack empty and makes it the guest's from
        // the three. Neither touches FPUStatus.
        void* storeStackAddress() const noexcept
        {
            return m_StoreStack;
        }

        void* loadStackAddress() const noexcept
        {
            return m_LoadStack;
        }

        // storeStack for host code: the guest's stack, where FloatStackHome says it is in the
        // host's, into the context, with the host's left empty, as the host's convention
        // has it. Nothing elsewhere, and on hosts without one, whose FloatStackHome stays
        // Context.
        void homeStack(ThreadContext& context) const;

        // The host's floating-point state as FNSAVE writes it, on hosts that have one: the
        // control, status and tag words, the last instruction's addresses and the registers.
        using StackImage = std::array<std::uint8_t, 108>;

        // Writes the host's floating-point state into image and leaves it as it was: false,
        // and image untouched, on hosts without one.
        bool snapshotStack(StackImage& image) const
        {
            if (m_SnapshotStack == nullptr)
            {
                return false;
            }
            m_SnapshotStack(&image);
            return true;
        }

        // Sets the host's floating-point state aside in image, with the stack left empty and
        // the control word as it was, for host code that may use it; restoreStack puts it
        // back. false, and image untouched, on hosts without one.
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
        std::array<Part, 10> parts() const noexcept;

    private:
        using StackFunction = void (*)(ThreadContext*);
        using SnapshotFunction = void (*)(StackImage*);

        EnterFunction m_Enter = nullptr;
        StackFunction m_HomeStack = nullptr;
        SnapshotFunction m_SnapshotStack = nullptr;
        SnapshotFunction m_SetAsideStack = nullptr;
        SnapshotFunction m_RestoreStack = nullptr;
        void* m_Exit = nullptr;
        void* m_ExitStatus = nullptr;
        void* m_Miss = nullptr;
        void* m_Hook = nullptr;
        void* m_Call = nullptr;
        void* m_Leave = nullptr;
        void* m_Sentinel = nullptr;
        void* m_StoreStack = nullptr;
        void* m_LoadStack = nullptr;
        // Where the stubs' code ends.
        void* m_End = nullptr;
    };
}
