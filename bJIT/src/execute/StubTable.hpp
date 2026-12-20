#pragma once

#include <bjit/Error.hpp>
#include <bjit/guest/HostCall.hpp>

#include <asmjit/core.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace bjit::execute
{
    struct ThreadContext;

    /// Guest calls from host functions return here. bJIT reserves 0xFFFFFFF0 and up.
    constexpr guest::Address NestedReturnAddress = 0xFFFFFFF4;

    /// The host code that switches between bJIT and translated code, for the host's
    /// processor: amd64/StubTable.cpp, which says which registers hold what.
    ///
    /// enter saves the host's callee-saved state, loads the guest's registers and flags from
    /// the context into the registers translated code keeps them in, with the context, the
    /// guest's base and what translated code marks its writes with, and calls its Target.
    /// Translated code leaves through exit, which stores the guest's registers and flags
    /// back, restores the host state and returns from enter. Neither touches the guest's
    /// stack.
    ///
    /// The host's stack pointer stays the host's: translated code runs below enter's frame,
    /// and a guest call is a host call, so that its return is a host return, which the
    /// processor predicts. Each return frame holds the host code that goes on after a call; a
    /// return lands there, with the guest address it returned to in a register, which that
    /// code checks. Below enter's frame lies the sentinel, a frame for returns with no host
    /// call to return to. It returns directly to the dispatcher for NestedReturnAddress
    /// and looks up any other address in the indirect branch table, staying in place.
    /// Frames left by guest code that does not return, such as a longjmp, are dropped
    /// whenever a stub finds them past StackLimit, and whenever the guest leaves for the
    /// dispatcher.
    class StubTable
    {
    public:
        /// The enter stub: runs the context's Target until translated code leaves.
        using EnterFunction = void (*)(ThreadContext*);

        /// Host code that translated code runs, with the guest's state in the context: the
        /// hooks of the instruction at EIP, or the host functions bound there. Returns 0 to go
        /// on in translated code, or else to leave for the dispatcher, which goes on at EIP.
        using HostRunner = std::uint32_t (*)(ThreadContext*);

        /// Assembles the stubs and places them in the runtime's code.
        ///
        /// @param runtime Where the stubs' code goes.
        /// @param guestBase guest::GetBase(), which is zero with identity addressing.
        /// @param runHooks What the hook stub runs.
        /// @param callHost What the call stub runs.
        /// @return The stubs, Unsupported where they cannot be encoded, or OutOfMemory where
        ///         the runtime cannot place them.
        static Result<StubTable> Create(asmjit::JitRuntime& runtime, std::uintptr_t guestBase, HostRunner runHooks, HostRunner callHost);

        /// Runs translated code from the context's Target until it leaves through exit.
        ///
        /// @param context The thread's state, loaded before and stored after.
        void Enter(ThreadContext& context) const
        {
            enter(&context);
        }

        /// @return Where translated code jumps with the guest's state live and EIP already
        ///         stored, to leave.
        void* GetExitAddress() const noexcept
        {
            return exit;
        }

        /// @return Where indirect branches go when the target is not in the table: see
        ///         BlockLinker.
        void* GetMissAddress() const noexcept
        {
            return miss;
        }

        /// Where a hooked instruction's translation goes first, with the guest's registers
        /// live and EIP, HookNext and HookResume stored. It stores the guest's state in the
        /// context, runs the hooks below the return frames, loads the state back and goes on
        /// at HookResume, or leaves as exit does.
        ///
        /// @return The hook stub.
        void* GetHookAddress() const noexcept
        {
            return hook;
        }

        /// How many call stubs there are: one for each of the traits a call may have.
        static constexpr std::uint32_t CallStubCount = 8;

        /// @param index A call stub's index, below CallStubCount.
        /// @return The traits it calls with.
        static constexpr guest::BindingTraits GetCallTraits(std::uint32_t index) noexcept
        {
            return { .KeepXMM = (index & 1) != 0, .UseHostControl = (index & 2) != 0, .KeepFlags = (index & 4) != 0 };
        }

        /// @param traits A call's traits.
        /// @return The index of the call stub that calls with them.
        static constexpr std::uint32_t GetCallIndex(guest::BindingTraits traits) noexcept
        {
            return (traits.KeepXMM ? 1u : 0u) | (traits.UseHostControl ? 2u : 0u) | (traits.KeepFlags ? 4u : 0u);
        }

        /// Where a bound address's translation goes, with the guest's registers live and EIP
        /// stored: as the hook stub, but it then returns to the EIP the host functions left,
        /// as the guest's return does, and keeps of the guest's state what @p traits say.
        ///
        /// @param traits What the call keeps, see guest::BindingTraits.
        /// @return The call stub.
        void* GetCallAddress(guest::BindingTraits traits) const noexcept
        {
            return calls[GetCallIndex(traits)];
        }

#if defined(__aarch64__)
        /// @return Shared exit for a direct branch whose slot has yet to be linked.
        void* GetDirectMissAddress() const noexcept
        {
            return directMiss;
        }
#endif

        /// A part of the stubs' code, for profilers.
        struct Part
        {
            const char* Name;     ///< The part's symbol name.
            std::uintptr_t Start; ///< Where its code starts.
            std::size_t Size;     ///< Its code's size in bytes.
        };

        /// @return The stubs' code, by part: enter, the sentinel, exit, the indirect miss, the
        ///         hook stub and the call stub.
        std::array<Part, 6> GetParts() const noexcept;

    private:
        EnterFunction enter = nullptr; ///< The enter stub; see Enter.
#if defined(__aarch64__)
        void* directMiss = nullptr; ///< See GetDirectMissAddress.
#endif
        void* exit = nullptr;                     ///< See GetExitAddress.
        void* miss = nullptr;                     ///< See GetMissAddress.
        void* hook = nullptr;                     ///< See GetHookAddress.
        std::array<void*, CallStubCount> calls{}; ///< See GetCallAddress.
        void* sentinel = nullptr;                 ///< The sentinel's host code.
        void* codeEnd = nullptr;                  ///< Where the stubs' code ends.
    };
}
