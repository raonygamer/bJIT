#pragma once

#include "execute/Dispatcher.hpp"
#include "execute/StandaloneThread.hpp"
#include "execute/ThreadContext.hpp"

#include <bjit/Execution.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

namespace bjit
{
    // Runs each guest thread on a host thread of its own, and collects how they stop.
    //
    // The first thread to stop abnormally, or to fail, ends the run: it requests a stop, and
    // the other threads end as Terminated when they next reach the dispatcher. A run ends when
    // no thread is left; wait then reports that first stop, or the last thread's exit.
    class ThreadTable
    {
    public:
        // stopping runs once a stop is requested, before the embedder's callback.
        ThreadTable(std::atomic<bool>& stopRequested, std::function<void()> stopping) :
            m_StopRequested(stopRequested),
            m_Stopping(std::move(stopping))
        {
        }

        ThreadTable(const ThreadTable&) = delete;
        ThreadTable& operator=(const ThreadTable&) = delete;
        // Requests a stop and waits for the threads.
        ~ThreadTable();

        // Fails with Running while threads run.
        Result<void> setCallbacks(ExecutionCallbacks callbacks);

        // The environment must outlive the thread.
        Result<ThreadID> start(const ThreadStart& start, const ExecutionEnvironment& environment);
        // Fails with Running when called from guest code.
        Result<StopInfo> wait();
        void requestStop();

        // The guest thread the calling host thread runs, or zero.
        static ThreadID current() noexcept;

        // Calls function on the calling host thread, which is no guest thread: attached the
        // first time, with its memory placed from searchFrom on where no kernel lays it out.
        // See guest::Machine::Call. The environment must outlive the table.
        GuestCallResult callAttached(const ExecutionEnvironment& environment, guest::Address searchFrom, guest::Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers);

        // A host thread that calls guest code without being a guest thread: its context,
        // its dispatcher and, without a kernel, its memory.
        struct AttachedThread
        {
            ThreadID ID = 0;
            ThreadContext Context{};
            guest::Address StackPointer = 0;
            std::unique_ptr<Dispatcher> Runner;
            std::optional<StandaloneThread> Memory;
        };

        // The attached threads, shared with the host threads, which detach as they exit and
        // may outlive the table.
        struct Attachments
        {
            std::mutex Mutex;
            std::unordered_map<ThreadID, std::unique_ptr<AttachedThread>> Threads;
            std::function<void(ThreadID)> Detached;
            bool Closed = false;

            void detach(ThreadID id);
        };

    private:
        struct Thread
        {
            ThreadID ID;
            std::unique_ptr<ThreadContext> Context;
            std::thread Host;
            bool Finished = false;
        };

        void runThread(Thread& thread, const ExecutionEnvironment& environment);
        Result<AttachedThread*> attach(const ExecutionEnvironment& environment, guest::Address searchFrom);
        // A stop that is not a normal end of the thread, for the run's outcome.
        void stopAbnormally(Result<StopInfo> result);
        void finish(Thread& thread, Result<StopInfo> result);
        // Joins threads that have finished. Called without the lock held.
        void reapFinished();

        std::atomic<bool>& m_StopRequested;
        std::function<void()> m_Stopping;
        ExecutionCallbacks m_Callbacks;

        std::mutex m_Mutex;
        std::condition_variable m_Changed;
        std::list<Thread> m_Threads;
        std::size_t m_Running = 0;
        ThreadID m_NextID = 1;
        // How the current run ends: its first abnormal stop or failure, else the last exit.
        std::optional<Result<StopInfo>> m_Outcome;
        bool m_OutcomeFinal = false;

        std::shared_ptr<Attachments> m_Attachments = std::make_shared<Attachments>();
    };
}
