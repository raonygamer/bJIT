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

        bool isNormalEnd(const Result<StopInfo>& result)
        {
            return result && (result->Reason == StopReason::ThreadExit || result->Reason == StopReason::Terminated);
        }
    }

    ThreadTable::~ThreadTable()
    {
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
            return fail(ErrorCode::Running, "callbacks cannot change while title threads run");
        }
        m_Callbacks = std::move(callbacks);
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
        if (s_CurrentThread != 0)
        {
            return fail(ErrorCode::Running, "a title thread cannot wait for the title to stop");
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
            return fail(ErrorCode::NotFound, "no title thread ran");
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
}
