#include "execute/ThreadTable.hpp"

#include "execute/FaultStack.hpp"

#include <format>
#include <vector>

namespace bjit
{
    namespace
    {
        constexpr std::uint32_t s_InitialEFLAGS = 0x202;
        constexpr std::uint32_t s_InitialMXCSR = 0x1F80;
        constexpr std::uint16_t s_InitialFPUControl = 0x027F;

        thread_local ThreadID s_CurrentThread = 0;

        // The stack an attached thread gets where no kernel lays one out.
        constexpr std::uint32_t s_AttachedStackSize = 0x10000;

        // The calling host thread's attachment, which it detaches as it exits.
        struct HostAttachment
        {
            std::weak_ptr<ThreadTable::Attachments> Table;
            ThreadTable::AttachedThread* Thread = nullptr;
            FaultStack Stack;

            HostAttachment() = default;
            HostAttachment(const HostAttachment&) = delete;
            HostAttachment& operator=(const HostAttachment&) = delete;

            ~HostAttachment()
            {
                release();
            }

            void release() noexcept
            {
                if (!Thread)
                {
                    return;
                }
                if (const std::shared_ptr<ThreadTable::Attachments> table = Table.lock())
                {
                    table->detach(Thread->ID);
                }
                Thread = nullptr;
                Table.reset();
                Stack = FaultStack();
                s_CurrentThread = 0;
            }
        };

        thread_local HostAttachment s_Attachment;

        bool isNormalEnd(const Result<StopInfo>& result)
        {
            return result && (result->Reason == StopReason::ThreadExit || result->Reason == StopReason::Terminated);
        }
    }

    void ThreadTable::Attachments::detach(ThreadID id)
    {
        std::unique_ptr<AttachedThread> thread;
        std::function<void(ThreadID)> detached;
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
        std::vector<ThreadID> attached;
        {
            std::scoped_lock lock(m_Attachments->Mutex);
            m_Attachments->Closed = true;
            for (const auto& entry : m_Attachments->Threads)
            {
                attached.push_back(entry.first);
            }
        }
        for (const ThreadID id : attached)
        {
            m_Attachments->detach(id);
        }
        bool running;
        {
            std::scoped_lock lock(m_Mutex);
            running = m_Running != 0;
        }
        if (running)
        {
            requestStop();
        }
        static_cast<void>(wait());
    }

    Result<void> ThreadTable::setCallbacks(ExecutionCallbacks callbacks)
    {
        std::scoped_lock lock(m_Mutex);
        if (m_Running != 0)
        {
            return fail(ErrorCode::Running, "callbacks cannot change while guest threads run");
        }
        m_Callbacks = std::move(callbacks);
        std::scoped_lock attachments(m_Attachments->Mutex);
        m_Attachments->Detached = m_Callbacks.ThreadDetached;
        return {};
    }

    Result<ThreadID> ThreadTable::start(const ThreadStart& start, const ExecutionEnvironment& environment)
    {
        reapFinished();

        auto context = std::make_unique<ThreadContext>();
        context->GPR[static_cast<std::size_t>(Register::ESP)] = start.StackPointer;
        context->EIP = start.EntryPoint;
        context->EFLAGS = s_InitialEFLAGS;
        context->MXCSR = s_InitialMXCSR;
        context->FPUControl = s_InitialFPUControl;
        context->KPCR = start.FSBase;

        std::scoped_lock lock(m_Mutex);
        if (m_StopRequested.load())
        {
            return fail(ErrorCode::Running, "a stop was requested; no thread may start until the run ends");
        }
        Thread& thread = m_Threads.emplace_back(Thread{ .ID = m_NextID++, .Context = std::move(context), .Host = {} });
        try
        {
            // The new thread cannot finish, and so touch its record, before the lock is released.
            thread.Host = std::thread([this, &thread, &environment]
            {
                runThread(thread, environment);
            });
        }
        catch (const std::system_error& error)
        {
            m_Threads.pop_back();
            return fail(ErrorCode::OutOfMemory, std::format("cannot create a host thread: {}", error.what()));
        }
        m_Running++;
        return thread.ID;
    }

    void ThreadTable::runThread(Thread& thread, const ExecutionEnvironment& environment)
    {
        s_CurrentThread = thread.ID;
        auto stack = FaultStack::create();
        if (!stack)
        {
            finish(thread, std::unexpected(std::move(stack.error())));
            return;
        }
        Dispatcher dispatcher(environment, thread.ID);
        auto result = dispatcher.run(*thread.Context);
        // The fault stack goes before the record is handed back.
        *stack = FaultStack();
        finish(thread, std::move(result));
    }

    void ThreadTable::finish(Thread& thread, Result<StopInfo> result)
    {
        if (result && m_Callbacks.ThreadStopped)
        {
            m_Callbacks.ThreadStopped(*result);
        }
        const bool abnormal = !isNormalEnd(result);
        if (abnormal)
        {
            requestStop();
        }

        std::scoped_lock lock(m_Mutex);
        if (!m_OutcomeFinal)
        {
            m_Outcome = std::move(result);
            m_OutcomeFinal = abnormal;
        }
        thread.Context.reset();
        thread.Finished = true;
        m_Running--;
        m_Changed.notify_all();
    }

    void ThreadTable::reapFinished()
    {
        std::vector<std::thread> finished;
        {
            std::scoped_lock lock(m_Mutex);
            for (auto it = m_Threads.begin(); it != m_Threads.end();)
            {
                if (it->Finished)
                {
                    finished.push_back(std::move(it->Host));
                    it = m_Threads.erase(it);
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

    Result<StopInfo> ThreadTable::wait()
    {
        // A thread that runs guest code would wait for itself; an attached thread between
        // calls may wait.
        if (Dispatcher::active())
        {
            return fail(ErrorCode::Running, "a guest thread cannot wait for the guest to stop");
        }
        std::optional<Result<StopInfo>> outcome;
        {
            std::unique_lock lock(m_Mutex);
            m_Changed.wait(lock, [this]
            {
                return m_Running == 0;
            });
            outcome = std::exchange(m_Outcome, std::nullopt);
            m_OutcomeFinal = false;
            m_StopRequested.store(false);
        }
        reapFinished();
        if (!outcome)
        {
            return fail(ErrorCode::NotFound, "no guest thread ran");
        }
        return std::move(*outcome);
    }

    void ThreadTable::requestStop()
    {
        if (m_StopRequested.exchange(true))
        {
            return;
        }
        if (m_Stopping)
        {
            m_Stopping();
        }
        if (m_Callbacks.StopRequested)
        {
            m_Callbacks.StopRequested();
        }
    }

    ThreadID ThreadTable::current() noexcept
    {
        return s_CurrentThread;
    }

    Result<ThreadTable::AttachedThread*> ThreadTable::attach(const ExecutionEnvironment& environment, guest::Address searchFrom)
    {
        if (s_Attachment.Thread && s_Attachment.Table.lock() == m_Attachments)
        {
            return s_Attachment.Thread;
        }
        // Attached to another guest::Machine's table, which this one replaced.
        s_Attachment.release();

        ThreadID id = 0;
        std::function<Result<ThreadStart>(ThreadID)> attached;
        {
            std::scoped_lock lock(m_Mutex);
            id = m_NextID++;
            attached = m_Callbacks.ThreadAttached;
        }
        auto thread = std::make_unique<AttachedThread>();
        thread->ID = id;
        ThreadStart start{};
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
            auto memory = StandaloneThread::create(0, s_AttachedStackSize, searchFrom);
            if (!memory)
            {
                return std::unexpected(std::move(memory.error()));
            }
            start = memory->start();
            thread->Memory.emplace(std::move(*memory));
        }
        auto stack = FaultStack::create();
        if (!stack)
        {
            return std::unexpected(std::move(stack.error()));
        }
        thread->StackPointer = start.StackPointer;
        thread->Context.EFLAGS = s_InitialEFLAGS;
        thread->Context.MXCSR = s_InitialMXCSR;
        thread->Context.FPUControl = s_InitialFPUControl;
        thread->Context.KPCR = start.FSBase;
        thread->Runner = std::make_unique<Dispatcher>(environment, id);

        AttachedThread* const record = thread.get();
        {
            std::scoped_lock lock(m_Attachments->Mutex);
            if (m_Attachments->Closed)
            {
                return fail(ErrorCode::Running, "the recompiler is being destroyed");
            }
            m_Attachments->Threads.emplace(id, std::move(thread));
        }
        s_Attachment.Table = m_Attachments;
        s_Attachment.Thread = record;
        s_Attachment.Stack = std::move(*stack);
        s_CurrentThread = id;
        return record;
    }

    GuestCallResult ThreadTable::callAttached(const ExecutionEnvironment& environment, guest::Address searchFrom, guest::Address function, std::span<const std::uint32_t> stack, std::span<const RegisterValue> registers)
    {
        if (m_StopRequested.load())
        {
            return { GuestCallStatus::Stopped, 0, 0 };
        }
        auto thread = attach(environment, searchFrom);
        if (!thread)
        {
            return { GuestCallStatus::Stopped, 0, 0 };
        }
        AttachedThread& attached = **thread;
        // Each call starts on the thread's empty stack, whatever the last one left.
        attached.Context.GPR[static_cast<std::size_t>(Register::ESP)] = attached.StackPointer;
        attached.Context.EFLAGS = s_InitialEFLAGS;
        const GuestCallResult result = attached.Runner->callAttached(attached.Context, function, stack, registers);
        if (const auto& stop = attached.Runner->stopInfo(); stop && !isNormalEnd(*stop))
        {
            stopAbnormally(*stop);
        }
        return result;
    }

    void ThreadTable::stopAbnormally(Result<StopInfo> result)
    {
        {
            std::scoped_lock lock(m_Mutex);
            if (!m_OutcomeFinal)
            {
                m_Outcome = std::move(result);
                m_OutcomeFinal = true;
            }
        }
        requestStop();
    }
}
