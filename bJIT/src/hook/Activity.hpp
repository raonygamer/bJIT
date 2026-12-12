#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

namespace bjit::hook
{
    /// Which threads run hooks, so that the code of hooks removed may go once no thread runs
    /// it.
    ///
    /// Each guest thread marks itself as it enters its outermost hook, before it looks the
    /// hook up, and clears the mark as it leaves; a wait, after the hooks are removed, waits
    /// for the threads marked at that moment to leave. Those that mark themselves later find
    /// the hooks gone.
    ///
    /// The marks are an asymmetric fence: a thread's mark is a plain store to its own state,
    /// ordered before its lookup by no more than a compiler barrier, and the wait issues a
    /// process barrier before it reads them. Where the system has none, the mark fences in
    /// full.
    ///
    /// @note Thread-safe.
    class Activity
    {
    public:
        /// Makes an activity with no threads, using a process barrier where the system has
        /// one.
        Activity();

        /// A guest thread's mark, known to the activity while it lives.
        ///
        /// @note Used by its own thread only, the wait aside.
        class Thread
        {
        public:
            /// Makes the thread's mark and registers it with an activity.
            ///
            /// @param activity The activity, which must outlive the mark.
            explicit Thread(Activity& activity);
            /// Unregisters the mark, so that a wait no longer waits for it.
            ~Thread();
            Thread(const Thread&) = delete;
            Thread& operator=(const Thread&) = delete;

            /// Notes that the thread enters a hook. Entering its outermost hook marks it,
            /// fenced before the hook is looked up.
            void Enter() noexcept
            {
                if (depth++ != 0)
                {
                    return;
                }
                // Odd while in a hook; only this thread writes it.
                state.store(state.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                if (activity.asymmetric)
                {
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                }
                else
                {
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                }
            }

            /// @return Whether the thread is in a hook. Asked by its own thread only.
            bool IsInHook() const noexcept
            {
                return depth != 0;
            }

            /// Notes that the thread leaves a hook. Leaving its outermost hook clears the
            /// mark, with release ordering.
            void Leave() noexcept
            {
                if (--depth == 0)
                {
                    state.store(state.load(std::memory_order_relaxed) + 1, std::memory_order_release);
                }
            }

        private:
            friend class Activity;

            Activity& activity;      ///< The activity it is registered with.
            std::uint32_t depth = 0; ///< How many hooks it is in, one in another.
            /// Counts entries and exits of the outermost hook: odd while in a hook. Only its
            /// own thread writes it; the wait reads it.
            std::atomic<std::uint32_t> state{ 0 };
            /// Tells this thread from one made later at the same place.
            std::uint64_t serial;
        };

        /// Marks the thread while it lives, or until released, where nothing it looked up
        /// turned out to be a hook. Made before the hooks are looked up.
        class Scope
        {
        public:
            /// Enters a hook on a thread.
            ///
            /// @param owner The thread's mark, which must outlive the scope.
            explicit Scope(Thread& owner) noexcept :
                thread(&owner)
            {
                owner.Enter();
            }

            /// Leaves the hook, unless released.
            ~Scope()
            {
                Release();
            }

            Scope(const Scope&) = delete;
            Scope& operator=(const Scope&) = delete;

            /// Leaves the hook now; later calls, and the destructor, do nothing.
            void Release() noexcept
            {
                if (thread)
                {
                    thread->Leave();
                    thread = nullptr;
                }
            }

        private:
            Thread* thread; ///< The thread's mark, or null once released.
        };

        /// Waits until every thread that was in a hook when it was called, the caller aside,
        /// has left it.
        ///
        /// @param timeout How long to wait at most.
        /// @param caller The calling thread's mark where it is a guest thread, or null.
        /// @return Whether they left in time; false where @p timeout passed first.
        bool Wait(std::chrono::milliseconds timeout, const Thread* caller);

    private:
        /// Whether the system has a process barrier, so that marks fence for the compiler
        /// only.
        const bool asymmetric;
        std::mutex registry;          ///< Guards threads and nextSerial.
        std::vector<Thread*> threads; ///< The marks of the threads that live.
        std::uint64_t nextSerial = 0; ///< The serial of the next mark made.
    };
}
