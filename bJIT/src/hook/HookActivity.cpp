#include "hook/HookActivity.hpp"

#include "support/ProcessBarrier.hpp"

#include <algorithm>
#include <thread>

namespace bjit
{
    HookActivity::HookActivity() :
        m_Asymmetric(processBarrierAvailable())
    {
    }

    HookActivity::Thread::Thread(HookActivity& activity) :
        m_Activity(activity)
    {
        const std::lock_guard lock(activity.m_Registry);
        m_Serial = activity.m_NextSerial++;
        activity.m_Threads.push_back(this);
    }

    HookActivity::Thread::~Thread()
    {
        const std::lock_guard lock(m_Activity.m_Registry);
        std::erase(m_Activity.m_Threads, this);
    }

    bool HookActivity::wait(std::chrono::milliseconds timeout, const Thread* caller)
    {
        // After it, every thread that marked itself has its mark seen here, and every one
        // that marks itself later looks the hooks up after their removal.
        if (m_Asymmetric)
        {
            processBarrier();
        }
        else
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }

        struct Marked
        {
            const Thread* Waited;
            std::uint64_t Serial;
            std::uint32_t State;
        };

        std::vector<Marked> marked;
        {
            const std::lock_guard lock(m_Registry);
            for (const Thread* thread : m_Threads)
            {
                const std::uint32_t state = thread->m_State.load(std::memory_order_acquire);
                if (thread != caller && (state & 1) != 0)
                {
                    marked.push_back({ thread, thread->m_Serial, state });
                }
            }
        }
        // A thread has left the hook it was in once its state changed, or it ended. The
        // registry is not held between looks, as a hook waited for may make a thread.
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;)
        {
            {
                const std::lock_guard lock(m_Registry);
                std::erase_if(marked, [this](const Marked& mark)
                {
                    const bool alive = std::ranges::find(m_Threads, mark.Waited) != m_Threads.end() && mark.Waited->m_Serial == mark.Serial;
                    return !alive || mark.Waited->m_State.load(std::memory_order_acquire) != mark.State;
                });
            }
            if (marked.empty())
            {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }
}
