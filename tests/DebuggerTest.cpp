#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

#include <chrono>
#include <semaphore>

namespace bjit::tests
{
    namespace
    {
        using namespace std::chrono_literals;

        /// Synthetic entry point, shared by the test threads.
        constexpr guest::Address Entry = SyntheticXBE::TextAddress;

        /// Starts a synthetic guest thread with a separate stack.
        ///
        /// @param machine Machine with a loaded image.
        /// @return The ID assigned by the machine.
        guest::ThreadID Start(guest::Machine& machine)
        {
            constexpr std::uint32_t Size = 0x10000;
            const auto base = machine.ReserveMemory(0x100000, 0x80000000, Size).value();
            BJIT_CHECK(machine.CommitMemory(base, Size));
            const auto stack = base + Size - 4;
            guest::Store(stack, guest::ThreadExitAddress);
            return machine.StartThread({ .EntryPoint = Entry, .StackPointer = stack, .FSBase = base }).value();
        }

        const TestCase Inspection("Debugger reads only mapped guest ranges, including both views of a mirror", []
        {
            guest::Machine machine;
            constexpr guest::Address Base = 0x42000000;
            constexpr guest::Address Mirror = 0x52000000;
            constexpr guest::Address Offset = guest::PageSize - 2;
            constexpr std::uint32_t Value = 0xABCD0123;
            std::uint32_t result = 0;
            auto bytes = std::as_writable_bytes(std::span(&result, 1));
            BJIT_CHECK(!machine.ReadMemory(0, bytes));
            BJIT_CHECK(!machine.ReadMemory(UINT32_MAX - 1, bytes));
            BJIT_CHECK(machine.ReserveMirroredMemoryAt(Base, Mirror, 0x10000));
            BJIT_CHECK(!machine.ReadMemory(Base, bytes));
            BJIT_CHECK(machine.CommitMemory(Base, guest::PageSize));
            BJIT_CHECK(!machine.ReadMemory(Mirror + Offset, bytes));
            BJIT_CHECK(machine.CommitMemory(Mirror + guest::PageSize, guest::PageSize));
            guest::Store(Base + Offset, Value);
            BJIT_CHECK(machine.ReadMemory(Mirror + Offset, bytes) && result == Value);
            BJIT_CHECK(machine.DecommitMemory(Mirror, guest::PageSize));
            BJIT_CHECK(!machine.ReadMemory(Base + Offset, bytes) && result == Value);
            BJIT_CHECK(machine.ReleaseMemory(Base));
            BJIT_CHECK(!machine.ReadMemory(Mirror + guest::PageSize, bytes));
        });

        const TestCase Instructions("Debugger steps through guest calls, branches and stores", []
        {
            // clang-format off
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                         //  0 xor eax,eax
                0x74, 0x01,                         //  2 jz first
                0xF4,                               //  4 hlt
                0xE8, 0x10, 0, 0, 0,                //  5 first: call bump
                0xE8, 0x0B, 0, 0, 0,                // 10 call bump
                0x66, 0x0F, 0x6E, 0xC0,             // 15 movd xmm0,eax
                0xA3, 0x00, 0x11, 0x01, 0,          // 19 mov [data],eax
                0x90,                               // 24 nop
                0xC3,                               // 25 ret
                0x40,                               // 26 bump: inc eax
                0xC3,                               // 27 ret
            };
            // clang-format on
            guest::Machine machine;
            BJIT_CHECK(!machine.GetDebugger());
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            auto& debugger = *machine.EnableDebugger().value();
            BJIT_CHECK(machine.GetDebugger() == &debugger);
            BJIT_CHECK(debugger.Pause());
            const auto id = Start(machine);
            BJIT_CHECK(!machine.EnableDebugger());
            auto stopped = debugger.Wait(0, 0, 2s);
            BJIT_CHECK(stopped && stopped->Registers.EIP == Entry && stopped->Thread == id && stopped->HostResume);
            guest::TranslationView plain = {};
            const auto live = machine.InspectTranslation(Entry, false, &plain);
            BJIT_CHECK(live && live->Debug && live->Changes.size() == 2);
            BJIT_CHECK(live->Changes.front().Stage == guest::TranslationStage::Probe);
            BJIT_CHECK(live->Changes.front().HostBytes == live->Instructions[1].first - plain.Instructions[1].first);
            BJIT_CHECK(machine.InspectTranslation(Entry)->Changes.empty());
            const auto step = [&](std::uint32_t offset, guest::StepKind kind = guest::StepKind::Into)
            {
                if (!stopped)
                {
                    return;
                }
                BJIT_CHECK(debugger.Step(id, kind));
                stopped = debugger.Wait(id, stopped->Sequence, 2s);
                BJIT_CHECK(stopped && stopped->Registers.EIP == Entry + offset && stopped->Reason == guest::DebugReason::Step);
            };
            std::uint32_t result = 0;
            auto bytes = std::as_writable_bytes(std::span(&result, 1));
            BJIT_CHECK(stopped && machine.ReadMemory(stopped->Registers.ESP, bytes) && result == guest::ThreadExitAddress);
            BJIT_CHECK(machine.ReadMemory(Entry, bytes) && result == 0x0174C031);
            step(2);
            BJIT_CHECK(stopped && (stopped->Registers.EFLAGS & 0x40) && stopped->Registers.EAX == 0);
            step(5);
            step(26);
            step(10, guest::StepKind::Out);
            BJIT_CHECK(stopped && stopped->Registers.EAX == 1);
            step(15, guest::StepKind::Over);
            BJIT_CHECK(stopped && stopped->Registers.EAX == 2);
            step(19);
            BJIT_CHECK(stopped && stopped->XMM[0].U32[0] == 2);
            BJIT_CHECK(guest::Load<std::uint32_t>(SyntheticXBE::DataAddress) != 2);
            step(24);
            BJIT_CHECK(machine.ReadMemory(SyntheticXBE::DataAddress, bytes) && result == 2);
            BJIT_CHECK(debugger.Resume());
            auto stop = machine.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit && stop->Registers.EAX == 2);
            BJIT_CHECK(debugger.GetThreads().empty());
        });

        const TestCase Breakpoints("Debugger preserves flags and ECX around probes and checks exact matches", []
        {
            // clang-format off
            constexpr std::uint8_t Code[] = {
                0xB9, 0x03, 0, 0, 0, // mov ecx,3
                0x31, 0xC0,          // xor eax,eax
                0x40,                // again: inc eax
                0xE2, 0xFD,          // loop again
                0x83, 0xF8, 0x03,    // cmp eax,3
                0x75, 0x01,          // jne fail
                0xC3,                // ret
                0xF4,                // fail: hlt
            };
            // clang-format on
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            auto& debugger = *machine.EnableDebugger().value();
            BJIT_CHECK(debugger.AddBreakpoint(Entry + 0x1000));
            BJIT_CHECK(debugger.AddBreakpoint(Entry + 7));
            BJIT_CHECK(!debugger.AddBreakpoint(Entry + 7));
            const auto initial = debugger.GetBreakpoints();
            BJIT_CHECK(initial.size() == 2 && initial[0].Location == Entry + 7 && initial[0].Thread == 0);
            const auto id = Start(machine);
            std::uint64_t sequence = 0;
            for (std::uint32_t iteration = 0; iteration < 3; ++iteration)
            {
                auto stopped = debugger.Wait(0, sequence, 2s);
                BJIT_CHECK(debugger.AddBreakpoint(Entry + 7, id));
                const auto points = debugger.GetBreakpoints();
                BJIT_CHECK(points.size() == 3 && points[1].Location == Entry + 7 && points[1].Thread == id);
                BJIT_CHECK(debugger.RemoveBreakpoint(Entry + 7, id));
                BJIT_CHECK(stopped && stopped->Reason == guest::DebugReason::Breakpoint && stopped->Registers.EIP == Entry + 7);
                if (!stopped || stopped->Registers.EIP != Entry + 7)
                {
                    machine.RequestStop();
                    break;
                }
                BJIT_CHECK(stopped->Registers.EAX == iteration && stopped->Registers.ECX == 3 - iteration);
                sequence = stopped->Sequence;
                BJIT_CHECK(debugger.Resume(id));
            }
            const auto stop = machine.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit && stop->Registers.ECX == 0);
            BJIT_CHECK(debugger.RemoveBreakpoint(Entry + 7));
            BJIT_CHECK(!debugger.RemoveBreakpoint(Entry + 7));
            BJIT_CHECK(initial.size() == 2 && debugger.GetBreakpoints().size() == 1);
            debugger.Close();
            BJIT_CHECK(debugger.GetBreakpoints().empty());
        });

        const TestCase Binding("Debugger leaves a blocked host function alone until it returns", []
        {
            constexpr std::uint8_t Code[] = { 0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, 0xC3 };
            std::binary_semaphore entered(0);
            std::binary_semaphore release(0);
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            auto& debugger = *machine.EnableDebugger().value();
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame&)
            {
                entered.release();
                release.try_acquire_for(2s);
            }, guest::CallingConvention::Stdcall, 0));
            const auto id = Start(machine);
            BJIT_CHECK(entered.try_acquire_for(2s));
            BJIT_CHECK(debugger.Pause(id));
            const auto pending = debugger.GetThreads();
            BJIT_CHECK(pending.size() == 1 && pending[0].Binding && pending[0].Status == guest::DebugStatus::Pausing);
            BJIT_CHECK(!debugger.GetSnapshot(id));
            release.release();
            const auto stopped = debugger.Wait(id, 0, 2s);
            BJIT_CHECK(stopped && stopped->Registers.EIP == Entry + 6);
            const auto after = debugger.GetThreads();
            BJIT_CHECK(after.size() == 1 && !after[0].Binding);
            BJIT_CHECK(debugger.Resume());
            BJIT_CHECK(machine.WaitForStop());
        });

        const TestCase Teardown("Debugger releases attached cleanup calls after closing a parked session", []
        {
            constexpr std::uint8_t Code[] = { 0xB8, 42, 0, 0, 0, 0xC3 };
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            auto& debugger = *machine.EnableDebugger().value();
            BJIT_CHECK(debugger.AddBreakpoint(Entry));
            BJIT_CHECK(debugger.Pause());
            Start(machine);
            BJIT_CHECK(debugger.Wait(0, 0, 2s));
            machine.RequestStop();
            BJIT_CHECK(machine.WaitForStop());
            debugger.Close();
            BJIT_CHECK(!debugger.Pause());
            BJIT_CHECK(!debugger.AddBreakpoint(Entry));
            const auto result = machine.Call(Entry, {});
            BJIT_CHECK(result.Status == guest::CallStatus::Returned && result.EAX == 42);
        });

        const TestCase Threads("Debugger pauses linked loops independently and shutdown interrupts pacing and stops", []
        {
            constexpr std::uint8_t Code[] = { 0x40, 0xEB, 0xFD };
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            auto& debugger = *machine.EnableDebugger().value();
            BJIT_CHECK(debugger.Pause());
            const auto first = Start(machine);
            const auto one = debugger.Wait(0, 0, 2s);
            const auto second = Start(machine);
            const auto two = debugger.Wait(0, one ? one->Sequence : 0, 2s);
            BJIT_CHECK(one && two && one->Thread == first && two->Thread == second);
            BJIT_CHECK(debugger.GetThreads().size() == 2);
            if (one && two)
            {
                BJIT_CHECK(debugger.Step(first));
                const auto after = debugger.Wait(first, one->Sequence, 2s);
                BJIT_CHECK(after && after->Registers.EIP == Entry + 1);
                const auto other = debugger.GetSnapshot(second);
                BJIT_CHECK(other && other->Sequence == two->Sequence);
                BJIT_CHECK(!debugger.Pace(first, 0));
                BJIT_CHECK(debugger.Pace(first, 1));
                BJIT_CHECK(!debugger.Wait(first, two->Sequence, 15ms));
                BJIT_CHECK(debugger.Pause(first));
                BJIT_CHECK(debugger.Wait(first, two->Sequence, 1s));
                BJIT_CHECK(debugger.Resume(first));
                BJIT_CHECK(!debugger.Wait(first, two->Sequence, 15ms));
                BJIT_CHECK(debugger.Pause());
                const auto paused = debugger.Wait(first, two->Sequence, 1s);
                BJIT_CHECK(paused && paused->Registers.EAX > 1);
                BJIT_CHECK(debugger.Pace(first, 1));
            }
            machine.RequestStop();
            const auto stop = machine.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::Terminated);
            BJIT_CHECK(debugger.GetThreads().empty());
        });
    }
}
