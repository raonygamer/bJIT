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

namespace bjit
{
    // Identifies a hook, to remove it with guest::Machine::unhook. Never zero, and not reused.
    enum class HookID : std::uint64_t
    {
    };

    // One of the guest's SSE registers, in the lanes it may be read as.
    union XMMRegister
    {
        std::uint8_t U8[16];
        std::uint32_t U32[4];
        std::uint64_t U64[2];
        float F32[4];
        double F64[2];
    };

    static_assert(sizeof(XMMRegister) == 16);

    // The guest's state at a hooked instruction, before the instruction runs: its registers,
    // which the hook may change, and where the thread goes on. The thread is the guest's, and
    // its memory is at the guest's addresses.
    class InstructionContext
    {
    public:
        // The storage is the thread's: eight registers in i386 encoding order, EFLAGS and
        // XMM0 to XMM7.
        BJIT_API InstructionContext(guest::Address address, guest::Address next, std::span<std::uint32_t, 8> registers, std::uint32_t& flags, std::span<XMMRegister, 8> xmm, guest::ThreadID thread, guest::Caller* caller) noexcept;

        // The hooked instruction, and the one after it.
        guest::Address address() const noexcept
        {
            return m_Address;
        }

        guest::Address nextAddress() const noexcept
        {
            return m_Next;
        }

        guest::ThreadID thread() const noexcept
        {
            return m_Thread;
        }

        std::uint32_t& registerValue(guest::Register reg) noexcept
        {
            return m_Registers[static_cast<std::size_t>(reg)];
        }

        std::uint32_t& flags() noexcept
        {
            return m_Flags;
        }

        XMMRegister& xmm(std::uint32_t index) noexcept
        {
            return m_XMM[index];
        }

        // The 32-bit value index slots above ESP: 0 is the top of the stack.
        BJIT_API std::uint32_t stackValue(std::uint32_t index) const noexcept;

        // Goes on at address instead of the hooked instruction, once the hooks there return.
        void continueAt(guest::Address address) noexcept
        {
            m_ContinueAt = address;
        }

        // Goes on after the hooked instruction, without running it.
        void skip() noexcept
        {
            m_ContinueAt = m_Next;
        }

        std::optional<guest::Address> continuation() const noexcept
        {
            return m_ContinueAt;
        }

        // Calls the guest function at function, as guest::CallFrame::Call does; the hooked
        // instruction's registers are restored afterwards, except EAX and EDX.
        BJIT_API guest::CallResult call(guest::Address function, std::span<const std::uint32_t> arguments);

        // Whether a guest call escaped or stopped: the thread then goes where the guest went,
        // and the context no longer describes the hooked instruction.
        bool ended() const noexcept
        {
            return m_Ended;
        }

    private:
        guest::Address m_Address;
        guest::Address m_Next;
        std::span<std::uint32_t, 8> m_Registers;
        std::uint32_t& m_Flags;
        std::span<XMMRegister, 8> m_XMM;
        guest::ThreadID m_Thread;
        guest::Caller* m_Caller;
        std::optional<guest::Address> m_ContinueAt;
        bool m_Ended = false;
    };

    // Runs on the guest's thread whenever it reaches the hooked instruction.
    using InstructionHook = MoveOnlyFunction<void(InstructionContext&) const>;

    // The guest's code changed by host code: hooks on its functions and instructions. Each
    // takes effect for translations made from then on, and drops those made before, so
    // that threads see it at their next entry; a thread already in a block runs it out.
    // Thread-safe; hooks may be added and removed while the guest runs, also from hooks.
    // Owned by the guest::Machine: see guest::Machine::GetHookManager.
    class HookManager
    {
    public:
        // Runs hook whenever a guest thread reaches the instruction at address, before it
        // runs. Hooks on one instruction run in the order they were added.
        BJIT_API HookID hookInstruction(guest::Address address, InstructionHook hook);

        // Calls function instead of the guest function at address. The function may run what
        // it replaces with guest::CallFrame::CallOriginal: the hook added before it at address, or
        // the guest's code. argumentCount and convention are as guest::Machine::BindFunction's.
        BJIT_API HookID hookFunction(guest::Address address, guest::HostFunction function, guest::CallingConvention convention, std::uint32_t argumentCount);

        // Calls after once the guest function at address has returned, with the frame of its
        // call: the result in EAX and EDX, which it may change, and the arguments in place.
        BJIT_API HookID hookReturn(guest::Address address, guest::HostFunction after, guest::CallingConvention convention, std::uint32_t argumentCount);

        // Removes a hook. Fails with NotFound where id is no hook, or one already removed.
        // A thread already in the hook runs it out: see waitForHooks.
        BJIT_API Result<void> unhook(HookID id);

        // Waits until every thread that was in a hook as it was called has left it, the
        // calling thread's own hooks aside: after removing hooks, before their code goes, as
        // a library unloaded. A thread counts until it leaves its outermost hook, whichever
        // hooks it is in, so a hook around a long-running guest function holds the wait.
        //
        // Then the functions of the hooks removed before the call are destroyed, with what
        // they hold, unless the calling thread is itself in a hook, which may be one of them:
        // so a library's hooks are removed and waited for from a thread in none, as a host
        // thread of its own. False where timeout passed first, when the code must stay.
        BJIT_API bool waitForHooks(std::chrono::milliseconds timeout);

        // The hooks on the instruction or function at address, in the order they run.
        BJIT_API std::vector<HookID> instructionHooksAt(guest::Address address) const;
        BJIT_API std::vector<HookID> functionHooksAt(guest::Address address) const;

        // For the guest::Machine.
        struct Parts;

        explicit HookManager(Parts& parts) noexcept :
            m_Parts(parts)
        {
        }

        HookManager(const HookManager&) = delete;
        HookManager& operator=(const HookManager&) = delete;

    private:
        Parts& m_Parts;
    };

    // A translation of the guest's code: the block that starts at an address.
    struct Translation
    {
        guest::Address Entry;
        // The block's host code, where the dispatcher enters it, and its size.
        const void* Code;
        std::size_t Size;
        // The guest instructions it holds.
        std::uint32_t Instructions;
    };
}
