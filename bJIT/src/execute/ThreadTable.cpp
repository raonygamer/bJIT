#include "execute/ThreadTable.hpp"

#include "execute/FaultStack.hpp"

#include <format>
#include <vector>

namespace bjit::execute
{
    namespace
    {
        /// A new thread's EFLAGS: interrupts enabled, and the reserved bit 1 set.
        constexpr std::uint32_t InitialEFLAGS = 0x202;
        /// A new thread's MXCSR: every SSE exception masked, rounding to nearest.
        constexpr std::uint32_t InitialMXCSR = 0x1F80;
        /// A new thread's x87 control word: every exception masked, double precision, rounding to
        /// nearest.
        constexpr std::uint16_t InitialFPUControl = 0x027F;

        /// The guest thread this host thread runs, or 0 for none: see ThreadTable::GetCurrent.
        thread_local guest::ThreadID CurrentThread = 0;

        /// The stack an attached thread gets where no kernel lays one out.
        constexpr std::uint32_t AttachedStackSize = 0x10000;

        /// The calling host thread's attachment, which it detaches as it exits.
        struct HostAttachment
        {
            std::weak_ptr<ThreadTable::Attachments> Table; ///< The table the thread is attached to.
            ThreadTable::AttachedThread* Thread = nullptr; ///< The attached thread, or null.
            FaultStack Stack;                              ///< The host thread's fault stack.

            HostAttachment() = default;
            HostAttachment(const HostAttachment&) = delete;
            HostAttachment& operator=(const HostAttachment&) = delete;

            /// Detaches the thread as it exits: see Release.
            ~HostAttachment()
            {
                Release();
            }

            /// Detaches the thread from its table where the table is still there, and drops the
            /// fault stack. Does nothing when no thread is attached.
            void Release() noexcept
            {
                if (!Thread)
                {
                    return;
                }
                if (const std::shared_ptr<ThreadTable::Attachments> table = Table.lock())
                {
                    table->Detach(Thread->ID);
                }
                Thread = nullptr;
                Table.reset();
                Stack = FaultStack();
                CurrentThread = 0;
            }
        };

        /// This host thread's attachment.
        thread_local HostAttachment Attachment;

        /// Whether a thread's run ended normally: by exiting or by being terminated.
        ///
        /// @param result The run's result.
        /// @return True where it stopped with ThreadExit or Terminated, false on an error or any
        ///         other reason.
        bool IsNormalEnd(const Result<guest::StopInfo>& result)
        {
            return result && (result->Reason == guest::StopReason::ThreadExit || result->Reason == guest::StopReason::Terminated);
        }
    }

    void ThreadTable::Attachments::Detach(guest::ThreadID id)
    {
        std::unique_ptr<AttachedThread> thread;
        std::function<void(guest::ThreadID)> detached;
        {
            std::scoped_lock lock(Mutex);
            const auto it = Threads.find(id);
            if (it == Threads.end())
            {
                return;
            }
            thread = std::move(it->second);
            Threads.erase(it);
            detached = Detached;
        }
        if (detached)
        {
            detached(id);
        }
    }

    ThreadTable::~ThreadTable()
    {
        // Attached threads that have not exited are detached now; their host threads find
        // the table gone.
        std::vector<guest::ThreadID> attached;
        {
            std::scoped_lock lock(attachmentTable->Mutex);
            attachmentTable->Closed = true;
            for (const auto& entry : attachmentTable->Threads)
            {
                attached.push_back(entry.first);
            }
        }
        // The caller can be one of the attachments. Release its thread-local ID and fault
        // stack now, while the machine that owns them still exists.
        if (Attachment.Thread && Attachment.Table.lock() == attachmentTable)
        {
            Attachment.Release();
        }
        for (const guest::ThreadID id : attached)
        {
            attachmentTable->Detach(id);
        }
        bool running;
        {
            std::scoped_lock lock(mutex);
            running = runningCount != 0;
        }
        if (running)
        {
            RequestStop();
        }
        static_cast<void>(Wait());
    }

    Result<void> ThreadTable::SetCallbacks(guest::ExecutionCallbacks callbacks)
    {
        std::scoped_lock lock(mutex);
        if (runningCount != 0)
        {
            return Fail(ErrorCode::Running, "callbacks cannot change while guest threads run");
        }
        executionCallbacks = std::move(callbacks);
        std::scoped_lock attachments(attachmentTable->Mutex);
        attachmentTable->Detached = executionCallbacks.ThreadDetached;
        return {};
    }

    Result<guest::ThreadID> ThreadTable::Start(const guest::ThreadStart& start, const Environment& environment)
    {
        ReapFinished();

        auto context = std::make_unique<ThreadContext>();
        context->GPR[static_cast<std::size_t>(guest::Register::ESP)] = start.StackPointer;
        context->EIP = start.EntryPoint;
        context->EFLAGS = InitialEFLAGS;
        context->MXCSR = InitialMXCSR;
        context->FPUControl = InitialFPUControl;
        context->KPCR = start.FSBase;

        std::scoped_lock lock(mutex);
        if (stopRequestedFlag.load())
        {
            return Fail(ErrorCode::Running, "a stop was requested; no thread may start until the run ends");
        }
        Thread& thread = threads.emplace_back(Thread{ .ID = nextID++, .Context = std::move(context), .Host = {} });
        try
        {
            // The new thread cannot finish, and so touch its record, before the lock is released.
            thread.Host = std::thread([this, &thread, &environment]
            {
                RunThread(thread, environment);
            });
        }
        catch (const std::system_error& error)
        {
            threads.pop_back();
            return Fail(ErrorCode::OutOfMemory, std::format("cannot create a host thread: {}", error.what()));
        }
        runningCount++;
        return thread.ID;
    }

    void ThreadTable::RunThread(Thread& thread, const Environment& environment)
    {
        CurrentThread = thread.ID;
        auto stack = FaultStack::Create();
        if (!stack)
        {
            Finish(thread, std::unexpected(std::move(stack.error())));
            return;
        }
        Dispatcher dispatcher(environment, thread.ID);
        auto result = dispatcher.Run(*thread.Context);
        // The fault stack goes before the record is handed back.
        *stack = FaultStack();
        Finish(thread, std::move(result));
    }

    void ThreadTable::Finish(Thread& thread, Result<guest::StopInfo> result)
    {
        if (result && executionCallbacks.ThreadStopped)
        {
            executionCallbacks.ThreadStopped(*result);
        }
        const bool abnormal = !IsNormalEnd(result);
        if (abnormal)
        {
            RequestStop();
        }

        std::scoped_lock lock(mutex);
        if (!outcomeFinal)
        {
            stopOutcome = std::move(result);
            outcomeFinal = abnormal;
        }
        thread.Context.reset();
        thread.Finished = true;
        runningCount--;
        changed.notify_all();
    }

    void ThreadTable::ReapFinished()
    {
        std::vector<std::thread> finished;
        {
            std::scoped_lock lock(mutex);
            for (auto it = threads.begin(); it != threads.end();)
            {
                if (it->Finished)
                {
                    finished.push_back(std::move(it->Host));
                    it = threads.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        for (std::thread& host : finished)
        {
            host.join();
        }
    }

    Result<guest::StopInfo> ThreadTable::Wait()
    {
        // A thread that runs guest code would wait for itself; an attached thread between
        // calls may wait.
        if (Dispatcher::GetActive())
        {
            return Fail(ErrorCode::Running, "a guest thread cannot wait for the guest to stop");
        }
        std::optional<Result<guest::StopInfo>> outcome;
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [this]
            {
                return runningCount == 0;
            });
            outcome = std::exchange(stopOutcome, std::nullopt);
            outcomeFinal = false;
            stopRequestedFlag.store(false);
        }
        ReapFinished();
        if (!outcome)
        {
            return Fail(ErrorCode::NotFound, "no guest thread ran");
        }
        return std::move(*outcome);
    }

    void ThreadTable::RequestStop()
    {
        if (stopRequestedFlag.exchange(true))
        {
            return;
        }
        if (stoppingCallback)
        {
            stoppingCallback();
        }
        if (executionCallbacks.StopRequested)
        {
            executionCallbacks.StopRequested();
        }
    }

    guest::ThreadID ThreadTable::GetCurrent() noexcept
    {
        return CurrentThread;
    }

    Result<ThreadTable::AttachedThread*> ThreadTable::Attach(const Environment& environment, guest::Address searchFrom)
    {
        if (Attachment.Thread && Attachment.Table.lock() == attachmentTable)
        {
            return Attachment.Thread;
        }
        // Attached to another guest::Machine's table, which this one replaced.
        Attachment.Release();

        guest::ThreadID id = 0;
        std::function<Result<guest::ThreadStart>(guest::ThreadID)> attached;
        {
            std::scoped_lock lock(mutex);
            id = nextID++;
            attached = executionCallbacks.ThreadAttached;
        }
        auto thread = std::make_unique<AttachedThread>();
        thread->ID = id;
        guest::ThreadStart start{};
        if (attached)
        {
            auto laidOut = attached(id);
            if (!laidOut)
            {
                return std::unexpected(std::move(laidOut.error()));
            }
            start = *laidOut;
        }
        else
        {
            auto memory = StandaloneThread::Create(0, AttachedStackSize, searchFrom);
            if (!memory)
            {
                return std::unexpected(std::move(memory.error()));
            }
            start = memory->Start();
            thread->Memory.emplace(std::move(*memory));
        }
        auto stack = FaultStack::Create();
        if (!stack)
        {
            return std::unexpected(std::move(stack.error()));
        }
        thread->StackPointer = start.StackPointer;
        thread->Context.EFLAGS = InitialEFLAGS;
        thread->Context.MXCSR = InitialMXCSR;
        thread->Context.FPUControl = InitialFPUControl;
        thread->Context.KPCR = start.FSBase;
        thread->Runner = std::make_unique<Dispatcher>(environment, id);

        AttachedThread* const record = thread.get();
        {
            std::scoped_lock lock(attachmentTable->Mutex);
            if (attachmentTable->Closed)
            {
                return Fail(ErrorCode::Running, "the machine is being destroyed");
            }
            attachmentTable->Threads.emplace(id, std::move(thread));
        }
        Attachment.Table = attachmentTable;
        Attachment.Thread = record;
        Attachment.Stack = std::move(*stack);
        CurrentThread = id;
        return record;
    }

    guest::CallResult ThreadTable::CallAttached(const Environment& environment, guest::Address searchFrom, guest::Address function, std::span<const std::uint32_t> stack, std::span<const guest::RegisterValue> registers)
    {
        if (stopRequestedFlag.load())
        {
            return { guest::CallStatus::Stopped, 0, 0 };
        }
        auto thread = Attach(environment, searchFrom);
        if (!thread)
        {
            return { guest::CallStatus::Stopped, 0, 0 };
        }
        AttachedThread& attached = **thread;
        // Each call starts on the thread's empty stack, whatever the last one left.
        attached.Context.GPR[static_cast<std::size_t>(guest::Register::ESP)] = attached.StackPointer;
        attached.Context.EFLAGS = InitialEFLAGS;
        const guest::CallResult result = attached.Runner->CallAttached(attached.Context, function, stack, registers);
        if (const auto& stop = attached.Runner->GetStopInfo(); stop && !IsNormalEnd(*stop))
        {
            StopAbnormally(*stop);
        }
        return result;
    }

    void ThreadTable::StopAbnormally(Result<guest::StopInfo> result)
    {
        {
            std::scoped_lock lock(mutex);
            if (!outcomeFinal)
            {
                stopOutcome = std::move(result);
                outcomeFinal = true;
            }
        }
        RequestStop();
    }
}
