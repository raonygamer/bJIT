#pragma once

#include <bjit/Error.hpp>
#include <bjit/Export.hpp>
#include <bjit/MoveOnlyFunction.hpp>
#include <bjit/guest/Execution.hpp>
#include <bjit/guest/HostCall.hpp>
#include <bjit/guest/Memory.hpp>
#include <chrono>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace bjit::hook
{
    /// Identifies a hook, to remove it with Manager::Unhook. Never zero, and not reused.
    enum class ID : std::uint64_t
    {
    };

    /// Registration metadata independent of the lifetime of the callback.
    struct Info
    {
        hook::ID ID;            ///< Stable registration identity.
        guest::Address Address; ///< Guest function or instruction.
        bool Instruction;       ///< Whether this receives an instruction context instead of a call frame.
        bool Enabled;           ///< Whether new dispatches run the hook.
    };

    /// The guest's state at a hooked instruction, before the instruction runs: its registers,
    /// which the hook may change, and where the thread goes on.
    ///
    /// The thread is the guest's, and its memory is at the guest's addresses. A context lives
    /// for one call of the hooks on the instruction.
    ///
    /// The guest's x87 and MMX registers stay in the host's while hooks run, and a hook
    /// leaves them as it finds them: a hook that uses the x87 where the guest's may hold
    /// values keeps them aside with guest::SaveFloatingState first and puts them back with
    /// guest::LoadFloatingState, see <bjit/guest/FloatingState.hpp>.
    class InstructionContext
    {
    public:
        /// Makes the context of a hooked instruction over the thread's own storage, which the
        /// context changes in place.
        ///
        /// @param address The hooked instruction's guest address.
        /// @param next The guest address of the instruction after it.
        /// @param registers The thread's eight general registers, in i386 encoding order.
        /// @param flags The thread's EFLAGS.
        /// @param xmm The thread's XMM0 to XMM7.
        /// @param thread The thread's ID.
        /// @param caller Runs guest calls on the thread for Call, or null, where Call then
        ///        reports Stopped.
        /// @param control The guest's saved x87 control word, or zero for a synthetic context without it.
        BJIT_API InstructionContext(guest::Address address, guest::Address next, std::span<std::uint32_t, 8> registers, std::uint32_t& flags, std::span<guest::XMMRegister, 8> xmm, guest::ThreadID thread, guest::Caller* caller, std::uint16_t control = 0) noexcept;

        /// @return The hooked instruction's guest address.
        guest::Address GetAddress() const noexcept
        {
            return address;
        }

        /// @return The guest address of the instruction after the hooked one.
        guest::Address GetNextAddress() const noexcept
        {
            return next;
        }

        /// @return The ID of the guest thread that reached the instruction.
        guest::ThreadID GetThread() const noexcept
        {
            return thread;
        }

        /// @return The guest's x87 control word on entry, before switching to host precision and rounding.
        std::uint16_t GetFPUControl() const noexcept
        {
            return fpuControl;
        }

        /// One of the thread's general registers, which the hook may read and change.
        ///
        /// @param reg The register.
        /// @return The register's value, in the thread's storage.
        std::uint32_t& GetRegister(guest::Register reg) noexcept
        {
            return registers[static_cast<std::size_t>(reg)];
        }

        /// @return The thread's EFLAGS, in its storage, which the hook may change.
        std::uint32_t& GetFlags() noexcept
        {
            return flags;
        }

        /// One of the thread's SSE registers, which the hook may read and change.
        ///
        /// @param index The register's number, 0 to 7 for XMM0 to XMM7; it is not checked.
        /// @return The register, in the thread's storage.
        guest::XMMRegister& GetXMM(std::uint32_t index) noexcept
        {
            return xmm[index];
        }

        /// Reads a 32-bit value from the guest's stack.
        ///
        /// @param index The value's slot above ESP: 0 is the top of the stack.
        /// @return The value @p index slots, of 4 bytes each, above ESP.
        BJIT_API std::uint32_t GetStackValue(std::uint32_t index) const noexcept;

        /// Goes on at another address instead of the hooked instruction, once the hooks
        /// there return.
        ///
        /// @param target The guest address the thread goes on at.
        void ContinueAt(guest::Address target) noexcept
        {
            continueAt = target;
        }

        /// Goes on after the hooked instruction, without running it.
        void Skip() noexcept
        {
            continueAt = next;
        }

        /// @return Where the thread goes on instead of the hooked instruction, as ContinueAt
        ///         or Skip set it, or nothing where it runs the instruction.
        std::optional<guest::Address> GetContinuation() const noexcept
        {
            return continueAt;
        }

        /// Calls a guest function, as guest::CallFrame::Call does. The hooked instruction's
        /// registers are restored afterwards, except EAX and EDX.
        ///
        /// @param function The guest function's address.
        /// @param arguments Its stack arguments, first argument first.
        /// @return How the call ended, and EAX and EDX where it returned. Stopped where the
        ///         context has no caller or has ended. A call that does not return ends the
        ///         context: see HasEnded.
        BJIT_API guest::CallResult Call(guest::Address function, std::span<const std::uint32_t> arguments);

        /// @return Whether a guest call escaped or stopped: the thread then goes where the
        ///         guest went, and the context no longer describes the hooked instruction.
        bool HasEnded() const noexcept
        {
            return ended;
        }

    private:
        guest::Address address;                   ///< See GetAddress.
        guest::Address next;                      ///< See GetNextAddress.
        std::span<std::uint32_t, 8> registers;    ///< See GetRegister.
        std::uint32_t& flags;                     ///< See GetFlags.
        std::span<guest::XMMRegister, 8> xmm;     ///< See GetXMM.
        guest::ThreadID thread;                   ///< See GetThread.
        guest::Caller* caller;                    ///< Runs Call, or null.
        std::optional<guest::Address> continueAt; ///< See GetContinuation.
        bool ended = false;                       ///< See HasEnded.
        std::uint16_t fpuControl;                 ///< See GetFPUControl.
    };

    /// Runs on the guest's thread whenever it reaches the hooked instruction, with the
    /// thread's state there.
    using InstructionHook = MoveOnlyFunction<void(InstructionContext&) const>;

    /// The guest's code changed by host code: hooks on its functions and instructions.
    ///
    /// Each hook takes effect for translations made from then on, and drops those made
    /// before, so that threads see it at their next entry; a thread already in a block runs
    /// it out.
    ///
    /// @note Thread-safe; hooks may be added and removed while the guest runs, also from
    ///       hooks. Owned by the guest::Machine: see guest::Machine::GetHookManager.
    class Manager
    {
    public:
        /// Runs a hook whenever a guest thread reaches an instruction, before the
        /// instruction runs. Hooks on one instruction run in the order they were added.
        ///
        /// @param address The guest address of the instruction.
        /// @param hook The hook, which the manager keeps until it is removed and waited for:
        ///        see Unhook and WaitForHooks.
        /// @return The hook's ID.
        BJIT_API ID HookInstruction(guest::Address address, InstructionHook hook);

        /// Calls a host function instead of a guest function. The host function may run
        /// what it replaces with guest::CallFrame::CallOriginal: the hook added before it at
        /// the address, or the guest's code.
        ///
        /// @param address The guest function's address.
        /// @param function The host function.
        /// @param convention How the guest passes its arguments, as for
        ///        guest::Machine::BindFunction.
        /// @param argumentCount How many 32-bit stack and register arguments it takes, as for
        ///        guest::Machine::BindFunction.
        /// @param traits What its calls keep of the guest's state, as for
        ///        guest::Machine::BindFunction: all of it unless the hook says otherwise. One
        ///        that keeps no XMM registers runs the original with those of the last
        ///        crossing, not its caller's: only for a function that takes none as input.
        /// @return The hook's ID.
        BJIT_API ID HookFunction(guest::Address address, guest::HostFunction function, guest::CallingConvention convention, std::uint32_t argumentCount, guest::BindingTraits traits = {});

        /// Calls a host function once a guest function has returned, with the frame of its
        /// call: the result in EAX and EDX, which it may change, and the arguments in place.
        /// It is not called where the guest function's call escaped or stopped.
        ///
        /// @param address The guest function's address.
        /// @param after The host function.
        /// @param convention How the guest passes its arguments, as for HookFunction.
        /// @param argumentCount How many 32-bit stack and register arguments it takes, as for
        ///        HookFunction.
        /// @return The hook's ID, which is that of a function hook.
        BJIT_API ID HookReturn(guest::Address address, guest::HostFunction after, guest::CallingConvention convention, std::uint32_t argumentCount);

        /// @return Installed hooks in ID order, including disabled ones. Base bindings are omitted.
        BJIT_API std::vector<Info> GetHooks() const;

        /// Changes a hook for future calls, retaining its callback, ID and position in the chain.
        /// Calls already in the old chain may finish. Only Unhook followed by WaitForHooks permits unload.
        ///
        /// @param id Registration to change.
        /// @param enabled Whether to include the callback.
        /// @return False for an unknown or removed registration.
        BJIT_API bool SetEnabled(ID id, bool enabled);

        /// Removes a hook. A thread already in the hook runs it out: see WaitForHooks.
        ///
        /// @param id The hook's ID.
        /// @return Nothing, or NotFound where @p id is no hook, or one already removed.
        BJIT_API Result<void> Unhook(ID id);

        /// Waits until every thread that was in a hook as it was called has left it, the
        /// calling thread's own hooks aside: after removing hooks, before their code goes, as
        /// a library unloaded. A thread counts until it leaves its outermost hook, whichever
        /// hooks it is in, so a hook around a long-running guest function holds the wait.
        ///
        /// Then the functions of the hooks removed before the call are destroyed, with what
        /// they hold, unless the calling thread is itself in a hook, which may be one of them:
        /// so a library's hooks are removed and waited for from a thread in none, as a host
        /// thread of its own.
        ///
        /// @param timeout How long to wait at most.
        /// @return Whether the threads left in time; false where @p timeout passed first,
        ///         when the code of the hooks removed must stay.
        BJIT_API bool WaitForHooks(std::chrono::milliseconds timeout);

        /// @param address The instruction's guest address.
        /// @return The hooks on the instruction, in the order they run.
        BJIT_API std::vector<ID> GetInstructionHooksAt(guest::Address address) const;
        /// @param address The function's guest address.
        /// @return The hooks on the function, in the order they run: the one added last
        ///         first.
        BJIT_API std::vector<ID> GetFunctionHooksAt(guest::Address address) const;

        /// The guest::Machine's state that the manager changes. For the guest::Machine.
        struct Parts;

        /// Makes the manager of a guest::Machine. For the guest::Machine.
        ///
        /// @param sharedParts The machine's state, which must outlive the manager.
        explicit Manager(Parts& sharedParts) noexcept :
            parts(sharedParts)
        {
        }

        Manager(const Manager&) = delete;
        Manager& operator=(const Manager&) = delete;

    private:
        Parts& parts; ///< The guest::Machine's state.
    };
}
