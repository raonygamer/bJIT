#include "hook/Activity.hpp"

#include "support/ProcessBarrier.hpp"

#include <algorithm>
#include <thread>

namespace bjit::hook
{
    Activity::Activity() :
        asymmetric(processBarrierAvailable())
    {
    }

    Activity::Thread::Thread(Activity& owner) :
        activity(owner)
    {
        const std::lock_guard lock(owner.registry);
        serial = owner.nextSerial++;
        owner.threads.push_back(this);
    }

    Activity::Thread::~Thread()
    {
        const std::lock_guard lock(activity.registry);
        std::erase(activity.threads, this);
    }

    bool Activity::Wait(std::chrono::milliseconds timeout, const Thread* caller)
    {
        // After it, every thread that marked itself has its mark seen here, and every one
        // that marks itself later looks the hooks up after their removal.
        if (asymmetric)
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
            const std::lock_guard lock(registry);
            for (const Thread* thread : threads)
            {
                const std::uint32_t state = thread->state.load(std::memory_order_acquire);
                if (thread != caller && (state & 1) != 0)
                {
                    marked.push_back({ thread, thread->serial, state });
                }
            }
        }
        // A thread has left the hook it was in once its state changed, or it ended. The
        // registry is not held between looks, as a hook waited for may make a thread.
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;)
        {
            {
                const std::lock_guard lock(registry);
                std::erase_if(marked, [this](const Marked& mark)
                {
                    const bool alive = std::ranges::find(threads, mark.Waited) != threads.end() && mark.Waited->serial == mark.Serial;
                    return !alive || mark.Waited->state.load(std::memory_order_acquire) != mark.State;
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
