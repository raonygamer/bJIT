#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

namespace bjit
{
    // Which threads run hooks, so that the code of hooks removed may go once no thread runs
    // it. Each title thread marks itself as it enters its outermost hook, before it looks the
    // hook up, and clears the mark as it leaves; a wait, after the hooks are removed, waits
    // for the threads marked at that moment to leave. Those that mark themselves later find
    // the hooks gone.
    //
    // The marks are an asymmetric fence: a thread's mark is a plain store to its own state,
    // ordered before its lookup by no more than a compiler barrier, and the wait issues a
    // process barrier before it reads them. Where the system has none, the mark fences in
    // full. Thread-safe.
    class HookActivity
    {
    public:
        HookActivity();

        // A title thread's mark, known to the activity while it lives. Used by its own
        // thread only, the wait aside.
        class Thread
        {
        public:
            explicit Thread(HookActivity& activity);
            ~Thread();
            Thread(const Thread&) = delete;
            Thread& operator=(const Thread&) = delete;

            void enter() noexcept
            {
                if (m_Depth++ != 0)
                {
                    return;
                }
                // Odd while in a hook; only this thread writes it.
                m_State.store(m_State.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                if (m_Activity.m_Asymmetric)
                {
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                }
                else
                {
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                }
            }

            // Whether the thread is in a hook. Its own thread's.
            bool inHook() const noexcept
            {
                return m_Depth != 0;
            }

            void leave() noexcept
            {
                if (--m_Depth == 0)
                {
                    m_State.store(m_State.load(std::memory_order_relaxed) + 1, std::memory_order_release);
                }
            }

        private:
            friend class HookActivity;

            HookActivity& m_Activity;
            std::uint32_t m_Depth = 0;
            std::atomic<std::uint32_t> m_State{ 0 };
            // Tells this thread from one made later at the same place.
            std::uint64_t m_Serial;
        };

        // Marks the thread while it lives, or until released, where nothing it looked up
        // turned out to be a hook. Made before the hooks are looked up.
        class Scope
        {
        public:
            explicit Scope(Thread& thread) noexcept :
                m_Thread(&thread)
            {
                thread.enter();
            }

            ~Scope()
            {
                release();
            }

            Scope(const Scope&) = delete;
            Scope& operator=(const Scope&) = delete;

            void release() noexcept
            {
                if (m_Thread)
                {
                    m_Thread->leave();
                    m_Thread = nullptr;
                }
            }

        private:
            Thread* m_Thread;
        };

        // Waits until every thread that was in a hook when it was called, caller aside (the
        // calling thread's mark where it is a title thread), has left it: false where timeout
        // passed first.
        bool wait(std::chrono::milliseconds timeout, const Thread* caller);

    private:
        const bool m_Asymmetric;
        std::mutex m_Registry;
        std::vector<Thread*> m_Threads;
        std::uint64_t m_NextSerial = 0;
    };
}
