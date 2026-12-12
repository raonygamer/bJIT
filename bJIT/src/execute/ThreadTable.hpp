#pragma once

#include "execute/Dispatcher.hpp"
#include "execute/StandaloneThread.hpp"
#include "execute/ThreadContext.hpp"

#include <bjit/guest/Execution.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

namespace bjit::execute
{
    /// Runs each guest thread on a host thread of its own, and collects how they stop.
    ///
    /// The first thread to stop abnormally, or to fail, ends the run: it requests a stop, and
    /// the other threads end as Terminated when they next reach the dispatcher. A run ends when
    /// no thread is left; Wait then reports that first stop, or the last thread's exit.
    class ThreadTable
    {
    public:
        /// Makes a table with no threads.
        ///
        /// @param stopRequested The flag a stop request sets, which the threads' dispatchers
        ///        read; Wait clears it.
        /// @param stopping Runs once a stop is requested, before the embedder's callback.
        ThreadTable(std::atomic<bool>& stopRequested, std::function<void()> stopping) :
            stopRequestedFlag(stopRequested),
            stoppingCallback(std::move(stopping))
        {
        }

        ThreadTable(const ThreadTable&) = delete;
        ThreadTable& operator=(const ThreadTable&) = delete;
        /// Detaches the attached threads, requests a stop and waits for the threads.
        ~ThreadTable();

        /// Sets what the table tells the embedder about its threads.
        ///
        /// @param callbacks The callbacks.
        /// @return Nothing, or Running while threads run.
        Result<void> SetCallbacks(guest::ExecutionCallbacks callbacks);

        /// Starts a guest thread on a host thread of its own.
        ///
        /// @param start Where it starts, its stack and its FS base.
        /// @param environment What it runs with, which must outlive the thread.
        /// @return Its ID, Running once a stop was requested and until Wait returns, or
        ///         OutOfMemory where no host thread can be made.
        Result<guest::ThreadID> Start(const guest::ThreadStart& start, const Environment& environment);

        /// Waits until no thread runs, and ends the run.
        ///
        /// @return How the run ended: its first abnormal stop or failure, else the last
        ///         thread's exit. Running when called from guest code, or NotFound where no
        ///         thread ran.
        Result<guest::StopInfo> Wait();

        /// Requests a stop, once per run: runs the stopping callback, then the embedder's.
        void RequestStop();

        /// @return The guest thread the calling host thread runs, or zero.
        static guest::ThreadID GetCurrent() noexcept;

        /// Calls a guest function on the calling host thread, which is no guest thread:
        /// attached the first time, with its memory placed from @p searchFrom on where no
        /// kernel lays it out. Each call starts on the thread's empty stack. See
        /// guest::Machine::Call.
        ///
        /// @param environment What it runs with, which must outlive the table.
        /// @param searchFrom Where to look for free guest space for the thread's memory.
        /// @param function The guest function's address.
        /// @param stack Its stack arguments, first argument first.
        /// @param registers Its register arguments.
        /// @return How the call ended, and EAX and EDX where it returned. Stopped where a
        ///         stop was requested or the thread cannot be attached.
        guest::CallResult CallAttached(const Environment& environment, guest::Address searchFrom, guest::Address function, std::span<const std::uint32_t> stack, std::span<const guest::RegisterValue> registers);

        /// A host thread that calls guest code without being a guest thread: its context,
        /// its dispatcher and, without a kernel, its memory.
        struct AttachedThread
        {
            guest::ThreadID ID = 0;                 ///< Its guest thread ID.
            ThreadContext Context{};                ///< Its state.
            guest::Address StackPointer = 0;        ///< ESP on its empty stack, where each call starts.
            std::unique_ptr<Dispatcher> Runner;     ///< Runs its calls.
            std::optional<StandaloneThread> Memory; ///< Its stack and control region, without a kernel.
        };

        /// The attached threads, shared with the host threads, which detach as they exit and
        /// may outlive the table.
        struct Attachments
        {
            std::mutex Mutex; ///< Guards the rest.
            /// The attached threads, by ID.
            std::unordered_map<guest::ThreadID, std::unique_ptr<AttachedThread>> Threads;
            /// The embedder's callback for a thread that detaches.
            std::function<void(guest::ThreadID)> Detached;
            bool Closed = false; ///< Set as the table is destroyed: no thread attaches after.

            /// Removes an attached thread and tells the embedder. Does nothing where it is
            /// not attached.
            ///
            /// @param id The thread's ID.
            void Detach(guest::ThreadID id);
        };

    private:
        /// A guest thread that Start started.
        struct Thread
        {
            guest::ThreadID ID;                     ///< Its ID.
            std::unique_ptr<ThreadContext> Context; ///< Its state, until it finishes.
            std::thread Host;                       ///< The host thread that runs it.
            bool Finished = false;                  ///< Whether it has stopped, for ReapFinished.
        };

        /// The host thread's body: runs the guest thread with a FaultStack until it stops.
        ///
        /// @param thread The thread.
        /// @param environment What it runs with.
        void RunThread(Thread& thread, const Environment& environment);

        /// Attaches the calling host thread, where it is not attached to this table yet.
        ///
        /// @param environment What it runs with.
        /// @param searchFrom Where to look for free guest space for its memory.
        /// @return The thread, the error of the embedder's ThreadAttached callback or of
        ///         laying out its memory, or Running while the table is destroyed.
        Result<AttachedThread*> Attach(const Environment& environment, guest::Address searchFrom);

        /// Records a stop that is not a normal end of the thread, for the run's outcome, and
        /// requests a stop.
        ///
        /// @param result How the thread stopped, or the error that stopped it.
        void StopAbnormally(Result<guest::StopInfo> result);

        /// Records how a thread stopped, tells the embedder, and requests a stop where it
        /// stopped abnormally.
        ///
        /// @param thread The thread.
        /// @param result How it stopped, or the error that stopped it.
        void Finish(Thread& thread, Result<guest::StopInfo> result);

        /// Joins threads that have finished. Called without the lock held.
        void ReapFinished();

        std::atomic<bool>& stopRequestedFlag;         ///< Set once a stop is requested.
        std::function<void()> stoppingCallback;       ///< Runs once a stop is requested.
        guest::ExecutionCallbacks executionCallbacks; ///< The embedder's callbacks.

        std::mutex mutex;                ///< Guards the threads and the outcome.
        std::condition_variable changed; ///< Signalled as a thread finishes.
        std::list<Thread> threads;       ///< The threads not reaped yet.
        std::size_t runningCount = 0;    ///< How many threads run.
        guest::ThreadID nextID = 1;      ///< The next thread's ID.
        /// How the current run ends: its first abnormal stop or failure, else the last exit.
        std::optional<Result<guest::StopInfo>> stopOutcome;
        bool outcomeFinal = false; ///< Whether stopOutcome is an abnormal stop, which stays.

        /// The attached threads.
        std::shared_ptr<Attachments> attachmentTable = std::make_shared<Attachments>();
    };
}
