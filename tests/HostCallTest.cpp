#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Where WithSumFunction puts the function, 0x40 into .text.
        constexpr guest::Address FunctionAddress = SyntheticXBE::TextAddress + 0x40;
        /// The memory ThreadAt gives each thread, for its stack and FS base.
        constexpr std::uint32_t ThreadMemorySize = 0x10000;

        /// Loads code as the entry point of a synthetic image, without running it.
        ///
        /// @param code The machine code for .text.
        /// @return The machine, with the image loaded or a failed check recorded.
        guest::Machine LoadCode(std::span<const std::uint8_t> code)
        {
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(code)).value()));
            return machine;
        }

        /// Runs the image loaded.
        ///
        /// @param machine The machine with the image loaded.
        /// @return Where the run stopped, or nothing where it failed, which is recorded as a
        ///         failed check.
        std::optional<guest::StopInfo> Run(guest::Machine& machine)
        {
            auto stop = machine.Run();
            BJIT_CHECK(stop);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        /// Lays out a stack that returns to ThreadExitAddress, as a kernel would, with the
        /// FS base at the bottom of the same reservation.
        ///
        /// @param machine The machine whose memory is reserved.
        /// @param entry Where the thread starts.
        /// @return The thread's start, or nothing where the memory could not be reserved or
        ///         committed.
        std::optional<guest::ThreadStart> ThreadAt(guest::Machine& machine, guest::Address entry)
        {
            auto base = machine.ReserveMemory(0x100000, 0x80000000, ThreadMemorySize);
            BJIT_CHECK(base);
            if (!base || !machine.CommitMemory(*base, ThreadMemorySize))
            {
                return std::nullopt;
            }
            const guest::Address stackPointer = *base + ThreadMemorySize - 4;
            guest::Store(stackPointer, guest::ThreadExitAddress);
            return guest::ThreadStart{ .EntryPoint = entry, .StackPointer = stackPointer, .FSBase = *base };
        }

        const TestCase Stdcall("A kernel export runs a host function and removes its arguments", []
        {
            constexpr std::uint8_t Code[] = {
                0x6A, 0x03,                         // push 3
                0x6A, 0x04,                         // push 4
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0x89, 0xC3,                         // mov ebx, eax
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            BJIT_CHECK(machine.BindKernelExport(1, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetArgument(0) * 10 + frame.GetArgument(1));
            }, guest::CallingConvention::Stdcall, 2));
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 43);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase Cdecl("A bound guest function leaves cdecl arguments to the caller", []
        {
            constexpr std::uint8_t Code[] = {
                0x6A, 0x05,                         // push 5
                0xE8, 0x39, 0x00, 0x00, 0x00,       // call function
                0x83, 0xC4, 0x04,                   // add esp, 4
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            machine.BindFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetArgument(0) * 2);
                frame.GetRegister(guest::Register::ESI) = 0x1234;
            }, guest::CallingConvention::Cdecl, 1);
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 10);
            BJIT_CHECK(stop->Registers.ESI == 0x1234);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase TopAddress("A function bound near the top of the 4 GB is called indirectly", []
        {
            constexpr guest::Address Function = 0xFFFFFFC0;
            constexpr std::uint8_t Code[] = {
                0xB8, 0xC0, 0xFF, 0xFF, 0xFF,       // mov eax, Function
                0xFF, 0xD0,                         // call eax
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            machine.BindFunction(Function, [](guest::CallFrame& frame)
            {
                frame.SetResult(7);
            }, guest::CallingConvention::Cdecl, 0);
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 7);
        });

        const TestCase Fastcall("Fastcall arguments come from ECX, EDX and then the stack", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x02, 0x00, 0x00, 0x00,       // mov ecx, 2
                0xBA, 0x03, 0x00, 0x00, 0x00,       // mov edx, 3
                0x6A, 0x04,                         // push 4
                0xE8, 0x2F, 0x00, 0x00, 0x00,       // call function
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            machine.BindFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult64((std::uint64_t(frame.GetArgument(0)) << 32) | (frame.GetArgument(1) * 10 + frame.GetArgument(2)));
            }, guest::CallingConvention::Fastcall, 3);
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 34);
            BJIT_CHECK(stop->Registers.EDX == 2);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase FallThrough("Code that runs straight into a bound address calls the host", []
        {
            constexpr std::uint8_t Code[] = {
                0x90,                               // nop
                0x90,                               // nop
                0xF4,                               // bound: hlt, never run
            };
            guest::Machine machine = LoadCode(Code);
            machine.BindFunction(SyntheticXBE::TextAddress + 2, [](guest::CallFrame& frame)
            {
                frame.SetResult(42);
            }, guest::CallingConvention::Stdcall, 0);
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 42);
        });

        const TestCase ExitThread("A host function can end the calling thread", []
        {
            constexpr std::uint8_t Code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xF4,                               // hlt, never run
            };
            guest::Machine machine = LoadCode(Code);
            BJIT_CHECK(machine.BindKernelExport(1, [](guest::CallFrame& frame)
            {
                frame.ExitThread();
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);

            BJIT_CHECK(machine.UnbindKernelExport(1));
            const auto unbound = Run(machine);
            BJIT_CHECK(unbound && unbound->Reason == guest::StopReason::KernelCall && unbound->KernelOrdinal == 1);
            BJIT_CHECK(machine.UnbindKernelExport(1).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(machine.BindKernelExport(0x200, {}, guest::CallingConvention::Stdcall, 0).error().Code == ErrorCode::InvalidArgument);
        });

        const TestCase KernelData("A kernel data export resolves to the bound address", []
        {
            constexpr std::uint8_t Code[] = {
                0xA1, 0x14, 0x11, 0x01, 0x00,       // mov eax, [thunk of ordinal 49]
                0x8B, 0x00,                         // mov eax, [eax]
                0xC3,                               // ret
            };
            constexpr guest::Address Data = SyntheticXBE::DataAddress + 0x80;
            guest::Machine machine = LoadCode(Code);
            guest::Store<std::uint32_t>(Data, 0xCAFE);
            BJIT_CHECK(machine.BindKernelData(49, Data));
            BJIT_CHECK(machine.BindKernelData(2, Data).error().Code == ErrorCode::NotFound);
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit && stop->Registers.EAX == 0xCAFE);
        });

        const TestCase Threads("Guest threads run on host threads of their own", []
        {
            constexpr std::uint8_t Code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            std::atomic<std::uint32_t> calls = 0;
            std::mutex mutex;
            std::vector<guest::StopInfo> stops;
            BJIT_CHECK(machine.SetExecutionCallbacks({
                .StopRequested = {},
                .ThreadStopped = [&](const guest::StopInfo& stop)
                {
                    std::scoped_lock lock(mutex);
                    stops.push_back(stop);
                },
            }));
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame& frame)
            {
                BJIT_CHECK(guest::Machine::GetCurrentThread() == frame.GetThread());
                calls++;
            }, guest::CallingConvention::Stdcall, 0));

            const auto first = ThreadAt(machine, SyntheticXBE::TextAddress);
            const auto second = ThreadAt(machine, SyntheticXBE::TextAddress);
            if (!first || !second)
            {
                return;
            }
            const auto firstID = machine.StartThread(*first);
            const auto secondID = machine.StartThread(*second);
            BJIT_CHECK(firstID && secondID && *firstID != *secondID);
            const auto stop = machine.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(calls == 2);
            BJIT_CHECK(stops.size() == 2);
            BJIT_CHECK(guest::Machine::GetCurrentThread() == 0);
            BJIT_CHECK(machine.WaitForStop().error().Code == ErrorCode::NotFound);
        });

        const TestCase AbnormalStop("An abnormal stop ends the other threads", []
        {
            constexpr std::uint8_t Code[] = {
                0xEB, 0xFE,                         // spin: jmp spin
                0xF4,                               // hlt
            };
            guest::Machine machine = LoadCode(Code);
            std::atomic<std::uint32_t> stopRequests = 0;
            std::atomic<std::uint32_t> terminated = 0;
            BJIT_CHECK(machine.SetExecutionCallbacks({
                .StopRequested = [&] { stopRequests++; },
                .ThreadStopped = [&](const guest::StopInfo& stop)
                {
                    terminated += stop.Reason == guest::StopReason::Terminated;
                },
            }));
            const auto spinning = ThreadAt(machine, SyntheticXBE::TextAddress);
            const auto halting = ThreadAt(machine, SyntheticXBE::TextAddress + 2);
            if (!spinning || !halting)
            {
                return;
            }
            BJIT_CHECK(machine.StartThread(*spinning));
            const auto haltingID = machine.StartThread(*halting);
            const auto stop = machine.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::UnsupportedInstruction);
            BJIT_CHECK(stop && haltingID && stop->Thread == *haltingID);
            BJIT_CHECK(terminated == 1);
            BJIT_CHECK(stopRequests == 1);
            BJIT_CHECK(!machine.IsStopRequested());
        });

        const TestCase RequestStop("A host function can stop the guest", []
        {
            constexpr std::uint8_t Code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xEB, 0xFE,                         // spin: jmp spin
            };
            guest::Machine machine = LoadCode(Code);
            std::optional<ErrorCode> startError;
            std::optional<ErrorCode> waitError;
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame&)
            {
                machine.RequestStop();
                startError = machine.StartThread({ .EntryPoint = SyntheticXBE::TextAddress, .StackPointer = 0, .FSBase = 0 }).error().Code;
                waitError = machine.WaitForStop().error().Code;
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::Terminated);
            BJIT_CHECK(startError == ErrorCode::Running);
            BJIT_CHECK(waitError == ErrorCode::Running);
        });

        const TestCase GuestMemory("Guest memory is reserved, committed and released at guest addresses", []
        {
            guest::Machine machine;
            // 64 KB, a multiple of every host's reservation granularity, so the end is exact.
            auto base = machine.ReserveMemory(0x200000, 0x80000000, 0x10000);
            BJIT_CHECK(base);
            if (!base)
            {
                return;
            }
            BJIT_CHECK(*base >= 0x200000);
            BJIT_CHECK(machine.ReserveMemoryAt(*base, 0x1000).error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(machine.CommitMemory(*base + 0x1800, 0x10));
            guest::Store<std::uint32_t>(*base + 0x1800, 0x11223344);
            BJIT_CHECK(guest::Load<std::uint32_t>(*base + 0x1800) == 0x11223344);
            BJIT_CHECK(guest::Load<std::uint32_t>(*base + 0x1000) == 0);
            BJIT_CHECK(machine.DecommitMemory(*base + 0x1000, 0x1000));
            BJIT_CHECK(machine.CommitMemory(*base + 0x1000, 0x1000));
            BJIT_CHECK(guest::Load<std::uint32_t>(*base + 0x1800) == 0);
            BJIT_CHECK(machine.CommitMemory(*base + 0xF000, 0x2000).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(machine.ReleaseMemory(*base + 0x1000).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(machine.ReleaseMemory(*base));
            auto again = machine.ReserveMemoryAt(*base, 0x1000);
            BJIT_CHECK(again && *again == *base);
        });

        const TestCase SharedPages("Guest page lifetimes remain independent on large host pages", []
        {
            constexpr guest::Address Base = 0x40000000;
            constexpr guest::Address Mirror = 0x50000000;
            constexpr auto Page = guest::PageSize;
            for (const bool mirrored : { false, true })
            {
                guest::Machine machine;
                const auto view = mirrored ? Mirror : Base;
                const auto reserved = mirrored ? machine.ReserveMirroredMemoryAt(Base, Mirror, 0x10000) : machine.ReserveMemoryAt(Base, 0x10000);
                BJIT_CHECK(reserved);
                if (!reserved)
                    continue;
                BJIT_CHECK(machine.CommitMemory(Base, 12 * Page));
                for (unsigned i = 0; i < 12; ++i)
                    guest::Store<std::uint32_t>(view + i * Page, i + 1);
                // Two partial edges and one entire 16 KB page.
                BJIT_CHECK(machine.DecommitMemory(view + Page, 10 * Page));
                std::uint32_t word = 0;
                auto bytes = std::as_writable_bytes(std::span(&word, 1));
                BJIT_CHECK(!machine.ReadMemory(Base + Page, bytes));
                BJIT_CHECK(!machine.ReadMemory(view + 10 * Page, bytes));
                BJIT_CHECK(machine.ReadMemory(Base, bytes) && word == 1);
                BJIT_CHECK(machine.ReadMemory(view + 11 * Page, bytes) && word == 12);
                BJIT_CHECK(machine.CommitMemory(Base, 12 * Page));
                for (unsigned i = 1; i < 11; ++i)
                    BJIT_CHECK(guest::Load<std::uint32_t>(view + i * Page) == 0);
                BJIT_CHECK(guest::Load<std::uint32_t>(Base) == 1);
                BJIT_CHECK(guest::Load<std::uint32_t>(Base + 11 * Page) == 12);
                // A hole wholly within one host page, then the last sibling.
                guest::Store<std::uint32_t>(Base + Page, 42);
                BJIT_CHECK(machine.DecommitMemory(Base + Page, Page));
                BJIT_CHECK(machine.DecommitMemory(view + Page, Page));
                BJIT_CHECK(machine.CommitMemory(view + Page, Page));
                BJIT_CHECK(guest::Load<std::uint32_t>(Base + Page) == 0);
                BJIT_CHECK(guest::Load<std::uint32_t>(Base) == 1);
                BJIT_CHECK(machine.DecommitMemory(Base + Page, 11 * Page));
                BJIT_CHECK(machine.DecommitMemory(view, Page));
                BJIT_CHECK(machine.CommitMemory(Base, Page));
                BJIT_CHECK(guest::Load<std::uint32_t>(view) == 0);
                BJIT_CHECK(machine.ReleaseMemory(Base));
            }
        });

        const TestCase MirroredMemory("Mirrored guest memory is one memory at two addresses", []
        {
            guest::Machine machine;
            constexpr guest::Address Base = 0x40000000;
            constexpr guest::Address Mirror = 0x50000000;
            auto reserved = machine.ReserveMirroredMemoryAt(Base, Mirror, 0x20000);
            BJIT_CHECK(reserved && *reserved == Base);
            if (!reserved)
            {
                return;
            }
            BJIT_CHECK(machine.ReserveMemoryAt(Mirror, 0x10000).error().Code == ErrorCode::AddressInUse);
            // Committed through the mirror, written through the base, read through both.
            BJIT_CHECK(machine.CommitMemory(Mirror + 0x1000, 0x1000));
            guest::Store<std::uint32_t>(Base + 0x1004, 0xCAFEF00D);
            BJIT_CHECK(guest::Load<std::uint32_t>(Mirror + 0x1004) == 0xCAFEF00D);
            guest::Store<std::uint32_t>(Mirror + 0x1008, 0x12345678);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x1008) == 0x12345678);
            // Decommitted pages come back zeroed at both addresses.
            BJIT_CHECK(machine.DecommitMemory(Base + 0x1000, 0x1000));
            BJIT_CHECK(machine.CommitMemory(Base + 0x1000, 0x1000));
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x1004) == 0);
            BJIT_CHECK(guest::Load<std::uint32_t>(Mirror + 0x1008) == 0);
            BJIT_CHECK(machine.ReleaseMemory(Base));
            auto again = machine.ReserveMemoryAt(Mirror, 0x10000);
            BJIT_CHECK(again && *again == Mirror);
        });

        /// The pages of written ranges, which hosts may split or merge differently.
        ///
        /// @param written The ranges written.
        /// @return The start of each page they touch, sorted, each once.
        std::vector<guest::Address> PagesOf(const std::vector<guest::AddressRange>& written)
        {
            std::vector<guest::Address> pages;
            for (const guest::AddressRange& range : written)
            {
                for (guest::Address page = range.Start; page < range.Start + range.Size; page += 0x1000)
                {
                    pages.push_back(page);
                }
            }
            std::sort(pages.begin(), pages.end());
            pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
            return pages;
        }

        const TestCase LateWatch("A cached store observes tracking enabled later on a mirrored reservation", []
        {
            constexpr std::uint8_t Code[] = {
                0x8B, 0x44, 0x24, 0x04, // mov eax, [esp+4]
                0xC7, 0x00, 1, 0, 0, 0, // mov dword [eax], 1
                0xC3, // ret
            };
            auto machine = LoadCode(Code);
            constexpr guest::Address Base = 0xC0000000;
            constexpr guest::Address Mirror = 0x40000000;
            BJIT_CHECK(machine.ReserveMirroredMemoryAt(Base, Mirror, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            const std::uint32_t args[] = { Mirror + 0x1FFE };
            BJIT_CHECK(machine.Call(SyntheticXBE::TextAddress, args).Status == guest::CallStatus::Returned);
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written) && written.empty());
            BJIT_CHECK(machine.Call(SyntheticXBE::TextAddress, args).Status == guest::CallStatus::Returned);
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            BJIT_CHECK((PagesOf(written) == std::vector<guest::Address>{ Base + 0x1000, Base + 0x2000 }));

            // Only the last two bytes land in the watched region.
            BJIT_CHECK(machine.ReserveMemoryAt(Mirror - 0x10000, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Mirror - 0x10000, 0x10000));
            const std::uint32_t crossing[] = { Mirror - 2 };
            written.clear();
            BJIT_CHECK(machine.Call(SyntheticXBE::TextAddress, crossing).Status == guest::CallStatus::Returned);
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            BJIT_CHECK(PagesOf(written) == std::vector<guest::Address>{ Base });
        });

        const TestCase TrackedWrites("Writes to tracked guest memory are reported once, through either view", []
        {
            constexpr std::uint8_t Code[] = {
                0xC7, 0x05, 0x04, 0x30, 0x00, 0x40, 0xDD, 0xCC, 0xBB, 0xAA, // mov dword [0x40003004], 0xAABBCCDD
                0xC7, 0x05, 0x08, 0x50, 0x00, 0x50, 0x01, 0x00, 0x00, 0x00, // mov dword [0x50005008], 1
                0xC3,                                                       // ret
            };
            guest::Machine machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            constexpr guest::Address Mirror = 0x50000000;
            BJIT_CHECK(machine.ReserveMirroredMemoryAt(Base, Mirror, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x8000));
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x8000, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            BJIT_CHECK(machine.TakeWrites(Base, 0x8000, written));
            BJIT_CHECK(written.empty());

            // Host code, through each view.
            guest::Store<std::uint32_t>(Base + 0x1000, 1);
            guest::Store<std::uint32_t>(Mirror + 0x2000, 2);
            BJIT_CHECK(machine.TakeWrites(Base, 0x8000, written));
            BJIT_CHECK((PagesOf(written) == std::vector<guest::Address>{ Base + 0x1000, Base + 0x2000 }));
            written.clear();
            BJIT_CHECK(machine.TakeWrites(Base, 0x8000, written));
            BJIT_CHECK(written.empty());

            // Guest code, reported at the addresses of the view asked about.
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint32_t>(Mirror + 0x3004) == 0xAABBCCDD);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x5008) == 1);
            BJIT_CHECK(machine.TakeWrites(Mirror, 0x8000, written));
            BJIT_CHECK((PagesOf(written) == std::vector<guest::Address>{ Mirror + 0x3000, Mirror + 0x5000 }));
            written.clear();

            // Decommitting counts as writing, and pages stay tracked once committed again.
            BJIT_CHECK(machine.DecommitMemory(Base + 0x6000, 0x1000));
            BJIT_CHECK(machine.CommitMemory(Base + 0x6000, 0x1000));
            BJIT_CHECK(machine.TakeWrites(Base, 0x8000, written));
            BJIT_CHECK(PagesOf(written) == std::vector<guest::Address>{ Base + 0x6000 });
            written.clear();
            guest::Store<std::uint32_t>(Base + 0x6000, 3);
            BJIT_CHECK(machine.TakeWrites(Base, 0x8000, written));
            BJIT_CHECK(PagesOf(written) == std::vector<guest::Address>{ Base + 0x6000 });
            BJIT_CHECK(machine.ReleaseMemory(Base));
        });

        /// Looking up a reservation again must see both views, partial pages and the lifetime of the mapping.
        const TestCase TrackedReservation("A repeated write query follows the current reservation", []
        {
            guest::Machine machine;
            constexpr guest::Address Base = 0x62000000;
            constexpr guest::Address Mirror = 0x72000000;
            constexpr std::uint32_t Size = 0x10000;
            BJIT_CHECK(machine.ReserveMirroredMemoryAt(Base, Mirror, Size));
            BJIT_CHECK(machine.CommitMemory(Base, Size));
            BJIT_CHECK(machine.TrackWrites(Base, Size));
            std::vector<guest::AddressRange> written;
            guest::Store<std::uint8_t>(Mirror + Size - 1, 1);
            BJIT_CHECK(machine.TakeWrites(Base + Size - 2, 2, written));
            BJIT_CHECK(PagesOf(written) == std::vector<guest::Address>{ Base + Size - guest::PageSize });
            written.clear();
            guest::Store<std::uint8_t>(Base, 2);
            BJIT_CHECK(machine.TakeWrites(Base, 0, written));
            BJIT_CHECK(written.empty());
            BJIT_CHECK(machine.TakeWrites(Mirror, 1, written));
            BJIT_CHECK(PagesOf(written) == std::vector<guest::Address>{ Mirror });
            written.clear();
            BJIT_CHECK(machine.ReleaseMemory(Base));
            BJIT_CHECK(machine.TrackWrites(Base, Size).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(machine.ReserveMemoryAt(Base, Size));
            BJIT_CHECK(machine.TakeWrites(Base, Size, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(machine.TrackWrites(Base, Size));
            BJIT_CHECK(machine.TakeWrites(Base, Size, written));
            BJIT_CHECK(written.empty());
        });

        const TestCase TrackedWritesAcross("Write tracking spans reservations and skips what is not reserved", []
        {
            guest::Machine machine;
            constexpr guest::Address First = 0x60000000;
            constexpr guest::Address Second = 0x60020000;
            constexpr guest::Address Untracked = 0x60040000;
            for (const guest::Address base : { First, Second, Untracked })
            {
                BJIT_CHECK(machine.ReserveMemoryAt(base, 0x10000));
                BJIT_CHECK(machine.CommitMemory(base, 0x10000));
            }
            BJIT_CHECK(machine.TrackWrites(First, Untracked - First));
            guest::Store<std::uint32_t>(First + 0xF000, 1);
            guest::Store<std::uint32_t>(Second, 2);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(First, Untracked - First, written));
            BJIT_CHECK((PagesOf(written) == std::vector<guest::Address>{ First + 0xF000, Second }));
            written.clear();
            BJIT_CHECK(machine.TakeWrites(First, Untracked - First + 0x1000, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(machine.TrackWrites(0x60010000, 0x1000).error().Code == ErrorCode::NotFound);
        });

        const TestCase IndexedMarks("Scaled absolute addresses wrap and mark all pages touched by an element", []
        {
            constexpr std::uint8_t Code[] = {
                0xBE, 0xFF, 0x03, 0x00, 0xC0, // mov esi, 0xC00003FF
                0xB8, 0x78, 0x56, 0x34, 0x12, // mov eax, 0x12345678
                0x89, 0x04, 0xB5, 0x00, 0x10, 0x00, 0x40, // mov [esi*4+0x40001000], eax
                0x8B, 0x0C, 0xB5, 0x00, 0x10, 0x00, 0x40, // mov ecx, [esi*4+0x40001000]
                0x89, 0x04, 0xB5, 0x02, 0x30, 0x00, 0x40, // mov [esi*4+0x40003002], eax
                0x89, 0x04, 0x75, 0x00, 0x58, 0x00, 0xC0, // mov [esi*2+0xC0005800], eax
                0x8D, 0x34, 0xB5, 0x00, 0x10, 0x00, 0x40, // lea esi, [esi*4+0x40001000]
                0xC3, // ret
            };
            auto machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.ECX == 0x12345678 && stop->Registers.ESI == Base + 0x1FFC);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            const std::vector<guest::Address> expected = { Base + 0x1000, Base + 0x3000, Base + 0x4000, Base + 0x5000, Base + 0x6000 };
            BJIT_CHECK(PagesOf(written) == expected);
        });

        const TestCase AbsoluteMarks("Absolute accesses mark exact pages and reload the page base after a call", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0x78, 0x56, 0x34, 0x12, // mov eax, 0x12345678
                0xA3, 0xFC, 0x0F, 0x00, 0x40, // mov [0x40000FFC], eax
                0xA3, 0xFE, 0x2F, 0x00, 0x40, // mov [0x40002FFE], eax
                0xA3, 0x00, 0x45, 0x00, 0x40, // mov [0x40004500], eax
                0x8B, 0x0D, 0x00, 0x45, 0x00, 0x40, // mov ecx, [0x40004500]
                0xE8, 0x17, 0x00, 0x00, 0x00, // call leaf
                0x8B, 0x15, 0x00, 0x45, 0x00, 0x40, // mov edx, [0x40004500]
                0x85, 0xC9, // test ecx, ecx
                0x74, 0x0C, // jz skip
                0x8B, 0x35, 0xFC, 0x6F, 0x00, 0x40, // mov esi, [0x40006FFC]
                0x89, 0x35, 0x00, 0x71, 0x00, 0x40, // mov [0x40007100], esi
                0xC3, // skip: ret
                0x90, // leaf: nop
                0xC3, // ret
            };
            auto machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            guest::Store<std::uint32_t>(Base + 0x6FFC, 0xA5B6C7D8);
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.ECX == 0x12345678 && stop->Registers.EDX == 0x12345678);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x7100) == 0xA5B6C7D8);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            const std::vector<guest::Address> expected = { Base, Base + 0x2000, Base + 0x3000, Base + 0x4000, Base + 0x7000 };
            BJIT_CHECK(PagesOf(written) == expected);
        });

        const TestCase FieldMarks("Direct field stores mark the effective address across page and region boundaries", []
        {
            constexpr std::uint8_t Code[] = {
                0x8B, 0x44, 0x24, 0x04, // mov eax, [esp+4]
                0x89, 0x80, 0xFC, 0x0F, 0, 0, // mov [eax+0xFFC], eax
                0xC3, // ret
            };
            auto machine = LoadCode(Code);
            constexpr guest::Address Base = 0x80000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base - 0x10000, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base - 0x10000, 0x10000));
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            for (const guest::Address target : { Base, Base + 0x1FFE, Base + 0x3000 })
            {
                const std::uint32_t args[] = { target - 0xFFC };
                BJIT_CHECK(machine.Call(SyntheticXBE::TextAddress, args).Status == guest::CallStatus::Returned);
                BJIT_CHECK(guest::Load<std::uint32_t>(target) == args[0]);
                std::vector<guest::AddressRange> written;
                BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
                std::vector<guest::Address> expected{ target & ~0xFFFu };
                if (target == Base + 0x1FFE)
                    expected.push_back(Base + 0x2000);
                BJIT_CHECK(PagesOf(written) == expected);
            }
        });

        const TestCase VectorMarks("Aligned vector stores mark one page and unaligned stores and groups can mark two", []
        {
            constexpr std::uint8_t Code[] = {
                0x66, 0x0F, 0x76, 0xC0, // pcmpeqd xmm0, xmm0
                0x39, 0xC0, // cmp eax, eax
                0xB8, 0xF0, 0x0F, 0x00, 0x40, // mov eax, 0x40000FF0
                0x0F, 0x29, 0x00, // movaps [eax], xmm0
                0xBB, 0x00, 0x20, 0x00, 0x40, // mov ebx, 0x40002000
                0x0F, 0x29, 0x03, // movaps [ebx], xmm0
                0xBA, 0xF8, 0x4F, 0x00, 0x40, // mov edx, 0x40004FF8
                0x0F, 0x11, 0x02, // movups [edx], xmm0
                0xBF, 0xF0, 0x7F, 0x00, 0x40, // mov edi, 0x40007FF0
                0x0F, 0x29, 0x07, // movaps [edi], xmm0
                0x0F, 0x29, 0x47, 0x10, // movaps [edi+16], xmm0
                0x0F, 0x94, 0xC0, // setz al
                0xC3, // ret
            };
            guest::Machine machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit && (stop->Registers.EAX & 255) == 1);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            const std::vector<guest::Address> expected = { Base, Base + 0x2000, Base + 0x4000, Base + 0x5000, Base + 0x7000, Base + 0x8000 };
            BJIT_CHECK(PagesOf(written) == expected);
            for (const auto offset : { 0xFFF, 0x2000, 0x4FFF, 0x5007, 0x7FFF, 0x800F })
            {
                BJIT_CHECK(guest::Load<std::uint8_t>(Base + offset) == 0xFF);
            }
        });

        const TestCase BranchMarks("A taken branch cannot skip the mark of an earlier store", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0x00, 0x10, 0x00, 0x40,             // mov eax, 0x40001000
                0xC7, 0x00, 1, 0, 0, 0,                  // mov dword [eax], 1
                0x0F, 0x57, 0xC0,                       // xorps xmm0, xmm0
                0x0F, 0x2F, 0xC0,                       // comiss xmm0, xmm0
                0x74, 0x07,                             // je done
                0xC7, 0x40, 0x04, 2, 0, 0, 0,           // mov dword [eax + 4], 2
                0xC3,                                   // done: ret
            };
            guest::Machine machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x1000) == 1);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x1004) == 0);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            BJIT_CHECK(PagesOf(written) == std::vector<guest::Address>{ Base + 0x1000 });
        });

        const TestCase ByteScan("Byte scans stop at the first zero and never read past the last mapped byte", []
        {
            constexpr guest::Address base = 0x40000000;
            const auto check = [&](unsigned from, unsigned length)
            {
                const auto address = base + from;
                const std::uint8_t code[] = {
                    0xB8, std::uint8_t(address), std::uint8_t(address >> 8), 0x00, 0x40, // mov eax, address
                    0xBA, 0x12, 0x34, 0x56, 0x78, // mov edx, 0x78563412
                    0x8A, 0x30,                   // mov dh, [eax]
                    0x40,                         // inc eax
                    0x84, 0xF6,                   // test dh, dh
                    0x75, 0xF9,                   // jnz back to mov
                    0xC3,                         // ret
                };
                auto machine = LoadCode(code);
                BJIT_CHECK(machine.ReserveMemoryAt(base, 0x10000));
                BJIT_CHECK(machine.CommitMemory(base, 0x10000));
                auto bytes = guest::ToPointer<std::uint8_t>(address);
                std::fill_n(bytes, length, 0x80);
                bytes[length] = 0;
                const auto stop = Run(machine);
                BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
                BJIT_CHECK(stop && stop->Registers.EAX == address + length + 1);
                BJIT_CHECK(stop && stop->Registers.EDX == 0x78560012);
                BJIT_CHECK(stop && (stop->Registers.EFLAGS & 0x8c5) == 0x44);
            };
            for (unsigned lane = 0; lane < 16; ++lane)
                check(0x101, 16 + lane);
            check(0x1ff9, 55);
            check(0xffff, 0);
            check(0xffd9, 38);
        });

        /// @param code Test program to extend.
        /// @param op Opcode followed by a little-endian dword.
        /// @param value Immediate operand.
        void AppendImmediate(std::vector<std::uint8_t>& code, std::uint8_t op, unsigned value)
        {
            code.push_back(op);
            for (unsigned shift = 0; shift < 32; shift += 8)
                code.push_back(std::uint8_t(value >> shift));
        }

        const TestCase ByteCopy("Byte copy loops write only through the first zero and mark exactly those pages", []
        {
            constexpr guest::Address base = 0x40000000;
            const auto check = [&](unsigned from, unsigned to, unsigned length)
            {
                std::vector<std::uint8_t> code;
                AppendImmediate(code, 0xB8, base + from); // mov eax, source
                AppendImmediate(code, 0xBA, to - from);   // mov edx, distance
                AppendImmediate(code, 0xB9, 0x12345678); // mov ecx, 0x12345678
                code.insert(code.end(), {
                    0x8A, 0x08,       // mov cl, [eax]
                    0x88, 0x0C, 0x02, // mov [edx+eax], cl
                    0x40,             // inc eax
                    0x84, 0xC9,       // test cl, cl
                    0x75, 0xF6,       // jnz back to mov
                    0xC3,             // ret
                });
                auto machine = LoadCode(code);
                BJIT_CHECK(machine.ReserveMemoryAt(base, 0x10000));
                BJIT_CHECK(machine.CommitMemory(base, 0x10000));
                auto memory = guest::ToPointer<std::uint8_t>(base);
                std::vector<std::uint8_t> expected(0x10000, 0xcc);
                for (unsigned i = 0; i < length; ++i)
                    expected[from + i] = std::uint8_t(i + 1);
                expected[from + length] = 0;
                std::copy(expected.begin(), expected.end(), memory);
                for (unsigned i = 0; i <= length; ++i)
                    expected[to + i] = expected[from + i];
                BJIT_CHECK(machine.TrackWrites(base, 0x10000));
                const auto stop = Run(machine);
                BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
                BJIT_CHECK(stop && stop->Registers.EAX == base + from + length + 1 && stop->Registers.ECX == 0x12345600);
                BJIT_CHECK(stop && stop->Registers.EDX == to - from && (stop->Registers.EFLAGS & 0x8c5) == 0x44);
                BJIT_CHECK(std::equal(expected.begin(), expected.end(), memory));
                std::vector<guest::AddressRange> writes;
                BJIT_CHECK(machine.TakeWrites(base, 0x10000, writes));
                std::vector<guest::Address> pages;
                for (auto page = to & ~0xfffu; page <= to + length; page += 0x1000)
                    pages.push_back(base + page);
                BJIT_CHECK(PagesOf(writes) == pages);
            };
            for (unsigned lane = 0; lane < 16; ++lane)
                check(0x1200, 0x4580, 17 + lane);
            check(0x1ff8, 0x3ff0, 79);
            check(0x1020, 0x101f, 63);
            check(0x1020, 0x1028, 6);
            check(0x1000, 0xffe0, 31);
        });

        const TestCase RepeatedCopy("Repeated copies preserve overlap, tails, flags and exact write marks", []
        {
            constexpr guest::Address base = 0x40000000;
            const auto check = [&](unsigned from, unsigned to, unsigned count, bool words, bool backward)
            {
                std::vector<std::uint8_t> code;
                code.push_back(0xF9);         // stc
                if (backward)
                    code.push_back(0xFD);     // std
                AppendImmediate(code, 0xB9, count);       // mov ecx, count
                AppendImmediate(code, 0xBE, base + from); // mov esi, source
                AppendImmediate(code, 0xBF, base + to);   // mov edi, destination
                code.push_back(0xF3);
                code.push_back(words ? 0xA5 : 0xA4);
                code.push_back(0xFC);         // cld
                code.push_back(0xC3);
                auto machine = LoadCode(code);
                BJIT_CHECK(machine.ReserveMemoryAt(base, 0x10000));
                BJIT_CHECK(machine.CommitMemory(base, 0x10000));
                auto memory = guest::ToPointer<std::uint8_t>(base);
                std::vector<std::uint8_t> expected(0x10000);
                for (unsigned i = 0; i < expected.size(); ++i)
                    memory[i] = expected[i] = std::uint8_t(i * 17 + i / 251);
                const unsigned width = words ? 4 : 1;
                std::vector<guest::Address> pages;
                for (unsigned i = 0; i < count; ++i)
                {
                    std::uint8_t value[4];
                    std::copy_n(expected.data() + from, width, value);
                    std::copy_n(value, width, expected.data() + to);
                    for (unsigned j = 0; j < width; ++j)
                    {
                        const auto page = (base + to + j) & ~0xfffu;
                        if (std::ranges::find(pages, page) == pages.end())
                            pages.push_back(page);
                    }
                    from += backward ? -width : width;
                    to += backward ? -width : width;
                }
                std::ranges::sort(pages);
                BJIT_CHECK(machine.TrackWrites(base, 0x10000));
                const auto stop = Run(machine);
                BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
                BJIT_CHECK(stop && stop->Registers.ECX == 0 && stop->Registers.ESI == base + from && stop->Registers.EDI == base + to);
                BJIT_CHECK(stop && (stop->Registers.EFLAGS & 1));
                BJIT_CHECK(std::equal(expected.begin(), expected.end(), memory));
                std::vector<guest::AddressRange> writes;
                BJIT_CHECK(machine.TakeWrites(base, 0x10000, writes));
                BJIT_CHECK(PagesOf(writes) == pages);
            };
            for (unsigned count = 4; count <= 16; ++count)
                check(0x1001, 0x3083, count, true, false);
            check(0x1FE5, 0x3000, 7, true, false);
            check(0x2000, 0x2010, 16, true, false);
            check(0x2000, 0x200F, 16, true, false);
            check(0x2000, 0x2001, 7, true, false);
            check(0x2040, 0x3000, 7, true, true);
            check(0x1000, 0x2FC0, 16, true, false);
            check(0x1000, 0x2FC1, 16, true, false);
            check(0x1005, 0x3082, 16, true, false);
            check(0x1000, 0x2FE0, 16, true, false);
            check(0x1000, 0x3000, 64, true, false);
            check(0x1003, 0x2FC3, 39, true, false);
            check(0x1FF1, 0x3000, 35, false, false);
            check(0x2000, 0x2001, 97, false, false);
            check(0x2000, 0x2004, 64, true, false);
            check(0x2000, 0x2010, 64, true, false);
            check(0x2020, 0x2000, 89, false, false);
            check(0x2020, 0x201F, 89, false, true);
            check(0x1000, 0x3000, 0, true, false);
        });

        const TestCase StoresMarked("Guest stores mark the pages they write, and keep the flags", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0x00, 0x10, 0x00, 0x40,       // mov eax, 0x40001000
                0xC7, 0x00, 0x01, 0x00, 0x00, 0x00, // mov dword [eax], 1
                0xBB, 0x00, 0x40, 0x00, 0x40,       // mov ebx, 0x40004000
                0x87, 0x1B,                         // xchg [ebx], ebx, which moves its own address
                0xBF, 0x00, 0x70, 0x00, 0x40,       // mov edi, 0x40007000
                0xB9, 0x00, 0x08, 0x00, 0x00,       // mov ecx, 0x800
                0x31, 0xC0,                         // xor eax, eax
                0xF3, 0xAB,                         // rep stosd, over two pages
                0xFD,                               // std
                0xBF, 0xFC, 0xBF, 0x00, 0x40,       // mov edi, 0x4000BFFC
                0xB9, 0x00, 0x04, 0x00, 0x00,       // mov ecx, 0x400
                0xF3, 0xAB,                         // rep stosd, a page downwards
                0xFC,                               // cld
                0x39, 0xC0,                         // cmp eax, eax
                0xBA, 0x00, 0xD0, 0x00, 0x40,       // mov edx, 0x4000D000
                0x89, 0x02,                         // mov [edx], eax
                0x0F, 0x94, 0xC1,                   // setz cl, after the mark
                0x88, 0x4A, 0x04,                   // mov [edx + 4], cl
                0x89, 0x82, 0xFC, 0xDF, 0xFF, 0xFF, // mov [edx - 0x2004], eax, a page's last dword
                0x89, 0x82, 0xFE, 0x1F, 0x00, 0x00, // mov [edx + 0x1FFE], eax, across two pages
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint8_t>(Base + 0xD004) == 1);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x4000) == Base + 0x4000);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            // Exactly the pages written: fills from their first byte to their last, in either
            // direction, and single stores the pages of their first and last bytes.
            std::vector<guest::Address> expected;
            for (const guest::Address page : { 0x1000u, 0x4000u, 0x7000u, 0x8000u, 0xA000u, 0xB000u, 0xD000u, 0xE000u, 0xF000u })
            {
                expected.push_back(Base + page);
            }
            BJIT_CHECK(PagesOf(written) == expected);
            written.clear();
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            BJIT_CHECK(written.empty());
        });

        const TestCase StoresShareMarks("Stores through registers the block keeps share their marks, still exactly", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0x44, 0x33, 0x22, 0x11,       // mov eax, 0x11223344
                0xBE, 0x00, 0x10, 0x00, 0x40,       // mov esi, 0x40001000
                0x89, 0x06,                         // mov [esi], eax
                0x89, 0x86, 0xFC, 0x0F, 0x00, 0x00, // mov [esi + 0xFFC], eax, a page's ends
                0xBF, 0xF8, 0x2F, 0x00, 0x40,       // mov edi, 0x40002FF8
                0x89, 0x07,                         // mov [edi], eax
                0xC6, 0x47, 0x08, 0x01,             // mov byte [edi + 8], 1, into the next page
                0xBB, 0x00, 0x50, 0x00, 0x40,       // mov ebx, 0x40005000
                0x89, 0x03,                         // mov [ebx], eax
                0x81, 0xC3, 0x00, 0x20, 0x00, 0x00, // add ebx, 0x2000
                0x89, 0x43, 0x04,                   // mov [ebx + 4], eax, through another EBX
                0xA3, 0x00, 0x90, 0x00, 0x40,       // mov [0x40009000], eax
                0xA3, 0x10, 0x90, 0x00, 0x40,       // mov [0x40009010], eax
                0xB9, 0x00, 0xD0, 0x00, 0x40,       // mov ecx, 0x4000D000
                0xBE, 0x00, 0xB0, 0x00, 0x40,       // mov esi, 0x4000B000
                0xC7, 0x01, 0x00, 0xF0, 0x00, 0x40, // mov dword [ecx], 0x4000F000
                0x89, 0x06,                         // mov [esi], eax
                0x87, 0x31,                         // xchg [ecx], esi, a store that moves ESI
                0x89, 0x46, 0x04,                   // mov [esi + 4], eax, at 0x4000F004
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            constexpr guest::Address Base = 0x40000000;
            BJIT_CHECK(machine.ReserveMemoryAt(Base, 0x10000));
            BJIT_CHECK(machine.CommitMemory(Base, 0x10000));
            BJIT_CHECK(machine.TrackWrites(Base, 0x10000));
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0x1FFC) == 0x11223344);
            BJIT_CHECK(guest::Load<std::uint8_t>(Base + 0x3000) == 1);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0xD000) == Base + 0xB000);
            BJIT_CHECK(guest::Load<std::uint32_t>(Base + 0xF004) == 0x11223344);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(machine.TakeWrites(Base, 0x10000, written));
            std::vector<guest::Address> expected;
            for (const guest::Address page : { 0x1000u, 0x2000u, 0x3000u, 0x5000u, 0x7000u, 0x9000u, 0xB000u, 0xD000u, 0xF000u })
            {
                expected.push_back(Base + page);
            }
            BJIT_CHECK(PagesOf(written) == expected);
        });

        /// A guest function at FunctionAddress, after padding: EAX = [esp + 4] + [esp + 8] + ECX.
        ///
        /// @param entry The entry point's machine code, before the padding.
        /// @return The machine code for .text.
        std::vector<std::uint8_t> WithSumFunction(std::span<const std::uint8_t> entry)
        {
            std::vector<std::uint8_t> code(entry.begin(), entry.end());
            code.resize(FunctionAddress - SyntheticXBE::TextAddress, 0x90);
            constexpr std::uint8_t Function[] = {
                0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp + 4]
                0x03, 0x44, 0x24, 0x08,             // add eax, [esp + 8]
                0x01, 0xC8,                         // add eax, ecx
                0xBA, 0x99, 0x00, 0x00, 0x00,       // mov edx, 0x99
                0xC3,                               // ret
            };
            code.insert(code.end(), std::begin(Function), std::end(Function));
            return code;
        }

        const TestCase CallFromHost("A host thread that is no guest thread calls a guest function", []
        {
            constexpr std::uint8_t Entry[] = { 0xC3 }; // ret
            const std::vector<std::uint8_t> code = WithSumFunction(Entry);
            guest::Machine machine = LoadCode(code);
            constexpr std::uint32_t Stack[] = { 3, 4 };
            constexpr guest::RegisterValue Registers[] = { { guest::Register::ECX, 10 } };
            BJIT_CHECK(guest::Machine::GetCurrentThread() == 0);
            const guest::CallResult first = machine.Call(FunctionAddress, Stack, Registers);
            BJIT_CHECK(first.Status == guest::CallStatus::Returned && first.EAX == 17 && first.EDX == 0x99);
            const guest::ThreadID attached = guest::Machine::GetCurrentThread();
            BJIT_CHECK(attached != 0);
            // The thread stays attached for its later calls.
            const guest::CallResult second = machine.Call(FunctionAddress, Stack);
            BJIT_CHECK(second.Status == guest::CallStatus::Returned && second.EAX == 7);
            BJIT_CHECK(guest::Machine::GetCurrentThread() == attached);
        });

        const TestCase AttachedTeardown("Destroying a machine releases its caller's attachment", []
        {
            {
                constexpr std::uint8_t Entry[] = { 0xC3 }; // ret
                guest::Machine machine = LoadCode(Entry);
                BJIT_CHECK(machine.Call(SyntheticXBE::TextAddress, {}).Status == guest::CallStatus::Returned);
                BJIT_CHECK(guest::Machine::GetCurrentThread());
            }
            BJIT_CHECK(!guest::Machine::GetCurrentThread());
        });

        const TestCase CallFromOtherThreads("Host threads are attached by the kernel and detached as they exit", []
        {
            constexpr std::uint8_t Entry[] = { 0xC3 }; // ret
            const std::vector<std::uint8_t> code = WithSumFunction(Entry);
            guest::Machine machine = LoadCode(code);
            std::mutex mutex;
            std::vector<guest::ThreadID> attached;
            std::vector<guest::ThreadID> detached;
            BJIT_CHECK(machine.SetExecutionCallbacks({
                .ThreadAttached = [&](guest::ThreadID id) -> Result<guest::ThreadStart>
            {
                {
                    std::scoped_lock lock(mutex);
                    attached.push_back(id);
                }
                auto start = ThreadAt(machine, 0);
                if (!start)
                {
                    return Fail(ErrorCode::OutOfMemory, "no stack");
                }
                return *start;
            },
                .ThreadDetached = [&](guest::ThreadID id)
            {
                std::scoped_lock lock(mutex);
                detached.push_back(id);
            },
            }));
            std::atomic<std::uint32_t> sums = 0;
            std::vector<std::thread> threads;
            for (std::uint32_t index = 0; index < 4; index++)
            {
                threads.emplace_back([&, index]
                {
                    const std::uint32_t stack[] = { index, 1 };
                    for (int call = 0; call < 100; call++)
                    {
                        const guest::CallResult result = machine.Call(FunctionAddress, stack);
                        if (result.Status == guest::CallStatus::Returned && result.EAX == index + 1)
                        {
                            sums++;
                        }
                    }
                });
            }
            for (std::thread& thread : threads)
            {
                thread.join();
            }
            BJIT_CHECK(sums == 400);
            std::scoped_lock lock(mutex);
            BJIT_CHECK(attached.size() == 4);
            std::ranges::sort(attached);
            std::ranges::sort(detached);
            BJIT_CHECK(attached == detached);
        });

        const TestCase CallFromHook("A hook's call into the guest keeps the thread's registers", []
        {
            constexpr std::uint8_t Entry[] = {
                0xB8, 0x55, 0x00, 0x00, 0x00,       // mov eax, 0x55
                0xB9, 0x02, 0x00, 0x00, 0x00,       // mov ecx, 2
                0x90,                               // nop, hooked
                0x89, 0xC3,                         // mov ebx, eax
                0xC3,                               // ret
            };
            const std::vector<std::uint8_t> code = WithSumFunction(Entry);
            guest::Machine machine = LoadCode(code);
            std::uint32_t called = 0;
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 10, [&](hook::InstructionContext&)
            {
                constexpr std::uint32_t Stack[] = { 20, 30 };
                constexpr guest::RegisterValue Registers[] = { { guest::Register::ECX, 100 } };
                const guest::CallResult result = machine.Call(FunctionAddress, Stack, Registers);
                called = result.Status == guest::CallStatus::Returned ? result.EAX : 0;
            });
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(called == 150);
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 0x55);
            BJIT_CHECK(stop->Registers.ECX == 2);
        });
    }
}

// clang-format on
