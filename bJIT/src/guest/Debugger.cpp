#include <bjit/guest/Debugger.hpp>

#include "execute/DebugPoint.hpp"
#include "execute/ThreadContext.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#if !defined(__aarch64__)
#include <immintrin.h>
#endif
#include <map>
#include <mutex>
#include <set>

namespace bjit::guest
{
    namespace
    {
        /// Clock used to pace instructions independently of the guest timer.
        using Clock = std::chrono::steady_clock;

        /// Captures the register file before waiting on the debugger.
        ///
        /// @param context Live instruction stub state.
        /// @param snapshot Destination owned by the thread's debugger record.
        void Capture(const execute::ThreadContext& context, DebugSnapshot& snapshot)
        {
            snapshot.Registers = context.GetRegisters();
            snapshot.Next = context.HookNext;
            snapshot.HostResume = context.HookResume;
            snapshot.MXCSR = context.MXCSR;
            std::memcpy(snapshot.XMM.data(), context.XMM, sizeof(context.XMM));
#if defined(__aarch64__)
            snapshot.FPUControl = context.FPUControl;
            snapshot.FPUStatus = context.FPUStatus;
            // The debugger's ST fields are 80-bit physical register dumps.
            // A64 has no physical x87 registers or tags.
            snapshot.FPUTags = 0;
#else
            alignas(16) std::array<std::uint8_t, 512> area{};
            _fxsave64(area.data());
            snapshot.FPUControl = context.FPUControl;
            std::memcpy(&snapshot.FPUStatus, area.data() + 2, sizeof(snapshot.FPUStatus));
            snapshot.FPUTags = area[4];
            for (std::size_t index = 0; index < snapshot.ST.size(); ++index)
            {
                std::memcpy(snapshot.ST[index].data(), area.data() + 32 + index * 16, snapshot.ST[index].size());
            }
#endif
        }

        /// One stable record per dispatcher, including threads attached by the host.
        struct Thread
        {
            std::array<std::atomic<std::uint8_t>, execute::ProbeCount> Probes{}; ///< Read without a lock by generated MOVZX.
            const std::atomic<Address>* Binding = nullptr;                       ///< Owned by the attached dispatcher.
            DebugStatus Status = DebugStatus::Running;                           ///< Command or stopped state.
            DebugSnapshot Snapshot{};                                            ///< Valid for readers only while parked.
            execute::DebugFlow Flow = execute::DebugFlow::Other;                 ///< Instruction at the last stop.
            StepKind Step = StepKind::Into;                                      ///< Outstanding step's extent.
            Clock::duration Interval{};                                          ///< Minimum time between paced instructions.
            Clock::time_point Deadline{};                                        ///< Next instruction's earliest start.

            /// Determines whether a step reached its destination.
            ///
            /// @param context State at the next original instruction.
            /// @return True once a step has finished.
            bool Reached(const execute::ThreadContext& context)
            {
                const auto& start = Snapshot.Registers;
                switch (Step)
                {
                case StepKind::Into:
                    return true;
                case StepKind::Over:
                    return Flow != execute::DebugFlow::Call || (context.EIP == Snapshot.Next && context.GetRegisters().ESP >= start.ESP);
                case StepKind::Out:
                    if (context.Flow == execute::DebugFlow::Return && context.GetRegisters().ESP >= start.ESP)
                    {
                        Step = StepKind::Into;
                    }
                    return false;
                }
                return false;
            }
        };
    }

    /// Mutex-protected control plane. The fast probe table only decides whether to enter it.
    struct Debugger::State
    {
        const std::atomic<bool>& Stop;         ///< Owned by the machine.
        std::mutex Mutex;                      ///< Protects the thread registry and commands.
        std::condition_variable Changed;       ///< Signals command, stop and thread changes.
        std::map<ThreadID, Thread> Threads;    ///< Stable addresses until the dispatcher exits.
        std::set<DebugBreakpoint> Breakpoints; ///< Exact matches checked on a positive probe.
        bool Closed = false;                   ///< No stops after the controller has left.
        bool PauseNew = false;                 ///< Park threads entering after a pause-all request.
        std::uint64_t Sequence = 0;            ///< Orders stops across threads.

        /// Publishes the checks required by a new command.
        ///
        /// @param id Guest thread ID.
        /// @param thread Live dispatcher record.
        void Update(ThreadID id, Thread& thread) const
        {
            const bool all = thread.Status != DebugStatus::Running;
            std::array<bool, execute::ProbeCount> active{};
            if (!all)
            {
                for (const auto& [address, owner] : Breakpoints)
                {
                    if (!owner || owner == id)
                    {
                        active[execute::ProbeIndex(address)] = true;
                    }
                }
            }
            for (std::size_t index = 0; index < active.size(); ++index)
            {
                thread.Probes[index].store(all || active[index], std::memory_order_relaxed);
            }
        }

        /// @param id Selected thread or zero for all.
        /// @param pause Whether to park or run.
        /// @return Whether the target exists or covers future threads.
        bool Control(ThreadID id, bool pause)
        {
            std::scoped_lock lock(Mutex);
            if (Closed || (id && !Threads.contains(id)))
            {
                return false;
            }
            if (!id)
            {
                PauseNew = pause;
            }
            for (auto& [key, thread] : Threads)
            {
                if ((!id || id == key) && !(pause && thread.Status == DebugStatus::Paused))
                {
                    thread.Status = pause ? DebugStatus::Pausing : DebugStatus::Running;
                    Update(key, thread);
                }
            }
            Changed.notify_all();
            return true;
        }

        /// @param breakpoint Address and optional thread.
        /// @param enabled Whether to add or remove it.
        /// @return True when the set changed.
        bool SetBreakpoint(DebugBreakpoint breakpoint, bool enabled)
        {
            std::scoped_lock lock(Mutex);
            if (Closed || (enabled ? !Breakpoints.insert(breakpoint).second : !Breakpoints.erase(breakpoint)))
            {
                return false;
            }
            for (auto& [key, thread] : Threads)
            {
                if (!breakpoint.Thread || key == breakpoint.Thread)
                {
                    const auto slot = execute::ProbeIndex(breakpoint.Location);
                    const bool active = enabled || thread.Status != DebugStatus::Running || std::ranges::any_of(Breakpoints, [key, slot](const DebugBreakpoint& other)
                    {
                        return (!other.Thread || other.Thread == key) && execute::ProbeIndex(other.Location) == slot;
                    });
                    thread.Probes[slot].store(active, std::memory_order_relaxed);
                }
            }
            Changed.notify_all();
            return true;
        }
    };

    Debugger::Debugger(const std::atomic<bool>& stop) :
        state(std::make_unique<State>(stop))
    {
    }

    Debugger::~Debugger() = default;

    const std::atomic<std::uint8_t>* Debugger::Attach(ThreadID id, const std::atomic<Address>& binding)
    {
        std::scoped_lock lock(state->Mutex);
        Thread& thread = state->Threads[id];
        thread.Binding = &binding;
        thread.Snapshot.Thread = id;
        thread.Status = state->PauseNew ? DebugStatus::Pausing : DebugStatus::Running;
        state->Update(id, thread);
        return thread.Probes.data();
    }

    void Debugger::Detach(ThreadID id)
    {
        std::scoped_lock lock(state->Mutex);
        state->Threads.erase(id);
        std::erase_if(state->Breakpoints, [id](const DebugBreakpoint& point)
        {
            return point.Thread == id;
        });
        state->Changed.notify_all();
    }

    std::vector<DebugBreakpoint> Debugger::GetBreakpoints() const
    {
        std::scoped_lock lock(state->Mutex);
        return { state->Breakpoints.begin(), state->Breakpoints.end() };
    }

    std::vector<DebugThread> Debugger::GetThreads() const
    {
        std::scoped_lock lock(state->Mutex);
        std::vector<DebugThread> result;
        result.reserve(state->Threads.size());
        for (const auto& [id, thread] : state->Threads)
        {
            result.push_back({ id, thread.Binding->load(std::memory_order_relaxed), thread.Status, thread.Snapshot.Sequence });
        }
        return result;
    }

    std::optional<DebugSnapshot> Debugger::GetSnapshot(ThreadID id) const
    {
        std::scoped_lock lock(state->Mutex);
        auto it = state->Threads.find(id);
        if (it == state->Threads.end() || it->second.Status != DebugStatus::Paused)
        {
            return std::nullopt;
        }
        return it->second.Snapshot;
    }

    std::optional<DebugSnapshot> Debugger::Wait(ThreadID id, std::uint64_t after, std::chrono::milliseconds timeout) const
    {
        std::unique_lock lock(state->Mutex);
        std::optional<DebugSnapshot> result;
        state->Changed.wait_for(lock, timeout, [&]
        {
            if (state->Closed || state->Stop.load() || (id && !state->Threads.contains(id)))
            {
                return true;
            }
            for (const auto& [key, thread] : state->Threads)
            {
                if ((!id || id == key) && thread.Status == DebugStatus::Paused && thread.Snapshot.Sequence > after)
                {
                    result = thread.Snapshot;
                    return true;
                }
            }
            return false;
        });
        return result;
    }

    bool Debugger::Pause(ThreadID id)
    {
        return state->Control(id, true);
    }

    bool Debugger::Resume(ThreadID id)
    {
        return state->Control(id, false);
    }

    bool Debugger::Step(ThreadID id, StepKind kind)
    {
        std::scoped_lock lock(state->Mutex);
        auto it = state->Threads.find(id);
        if (it == state->Threads.end() || it->second.Status != DebugStatus::Paused)
        {
            return false;
        }
        Thread& thread = it->second;
        thread.Step = kind == StepKind::Out && thread.Flow == execute::DebugFlow::Return ? StepKind::Into : kind;
        thread.Status = DebugStatus::Stepping;
        state->Changed.notify_all();
        return true;
    }

    bool Debugger::Pace(ThreadID id, std::uint32_t instructionsPerSecond)
    {
        std::scoped_lock lock(state->Mutex);
        auto it = state->Threads.find(id);
        if (state->Closed || !instructionsPerSecond || instructionsPerSecond > 1000000000 || it == state->Threads.end())
        {
            return false;
        }
        Thread& thread = it->second;
        thread.Interval = std::chrono::nanoseconds(1000000000 / instructionsPerSecond);
        thread.Deadline = Clock::now() + thread.Interval;
        thread.Status = DebugStatus::Paced;
        state->Update(id, thread);
        state->Changed.notify_all();
        return true;
    }

    bool Debugger::AddBreakpoint(Address address, ThreadID id)
    {
        return state->SetBreakpoint({ address, id }, true);
    }

    bool Debugger::RemoveBreakpoint(Address address, ThreadID id)
    {
        return state->SetBreakpoint({ address, id }, false);
    }

    void Debugger::Close()
    {
        std::scoped_lock lock(state->Mutex);
        state->Closed = true;
        state->PauseNew = false;
        state->Breakpoints.clear();
        for (auto& [id, thread] : state->Threads)
        {
            thread.Status = DebugStatus::Running;
            state->Update(id, thread);
        }
        state->Changed.notify_all();
    }

    void Debugger::Wake()
    {
        std::scoped_lock lock(state->Mutex);
        state->Changed.notify_all();
    }

    bool Debugger::Check(ThreadID id, const execute::ThreadContext& context)
    {
        std::unique_lock lock(state->Mutex);
        Thread& thread = state->Threads.at(id);
        while (!state->Closed && !state->Stop.load())
        {
            const bool hit = state->Breakpoints.contains({ context.EIP, 0 }) || state->Breakpoints.contains({ context.EIP, id });
            if (hit || thread.Status == DebugStatus::Pausing || (thread.Status == DebugStatus::Stepping && thread.Reached(context)))
            {
                DebugSnapshot& snapshot = thread.Snapshot;
                snapshot.Sequence = ++state->Sequence;
                snapshot.Reason = hit ? DebugReason::Breakpoint : DebugReason::Pause;
                if (!hit && thread.Status == DebugStatus::Stepping)
                {
                    snapshot.Reason = DebugReason::Step;
                }
                Capture(context, snapshot);
                thread.Flow = context.Flow;
                thread.Status = DebugStatus::Paused;
                state->Update(id, thread);
                state->Changed.notify_all();
                state->Changed.wait(lock, [&]
                {
                    return state->Stop.load() || thread.Status != DebugStatus::Paused;
                });
                return !state->Stop.load();
            }
            if (thread.Status != DebugStatus::Paced)
            {
                return true;
            }
            const auto now = Clock::now();
            if (now >= thread.Deadline)
            {
                thread.Deadline = now + thread.Interval;
                return true;
            }
            const auto deadline = thread.Deadline;
            state->Changed.wait_until(lock, deadline);
        }
        return !state->Stop.load();
    }
}
