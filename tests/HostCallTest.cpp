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
        constexpr guest::Address s_FunctionAddress = SyntheticXBE::TextAddress + 0x40;
        constexpr std::uint32_t s_ThreadMemorySize = 0x10000;

        guest::Machine loadCode(std::span<const std::uint8_t> code)
        {
            guest::Machine recompiler;
            BJIT_CHECK(recompiler.LoadXBE(xbe::File::Parse(SyntheticXBE::build(code)).value()));
            return recompiler;
        }

        std::optional<guest::StopInfo> run(guest::Machine& recompiler)
        {
            auto stop = recompiler.Run();
            BJIT_CHECK(stop);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        // Lays out a stack that returns to ThreadExitAddress, as a kernel would, with the
        // FS base at the bottom of the same reservation.
        std::optional<guest::ThreadStart> threadAt(guest::Machine& recompiler, guest::Address entry)
        {
            auto base = recompiler.ReserveMemory(0x100000, 0x80000000, s_ThreadMemorySize);
            BJIT_CHECK(base);
            if (!base || !recompiler.CommitMemory(*base, s_ThreadMemorySize))
            {
                return std::nullopt;
            }
            const guest::Address stackPointer = *base + s_ThreadMemorySize - 4;
            guest::Store(stackPointer, guest::ThreadExitAddress);
            return guest::ThreadStart{ .EntryPoint = entry, .StackPointer = stackPointer, .FSBase = *base };
        }

        const TestCase s_Stdcall("A kernel export runs a host function and removes its arguments", []
        {
            constexpr std::uint8_t code[] = {
                0x6A, 0x03,                         // push 3
                0x6A, 0x04,                         // push 4
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0x89, 0xC3,                         // mov ebx, eax
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(code);
            BJIT_CHECK(recompiler.BindKernelExport(1, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetArgument(0) * 10 + frame.GetArgument(1));
            }, guest::CallingConvention::Stdcall, 2));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 43);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase s_Cdecl("A bound guest function leaves cdecl arguments to the caller", []
        {
            constexpr std::uint8_t code[] = {
                0x6A, 0x05,                         // push 5
                0xE8, 0x39, 0x00, 0x00, 0x00,       // call function
                0x83, 0xC4, 0x04,                   // add esp, 4
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(code);
            recompiler.BindFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetArgument(0) * 2);
                frame.GetRegister(guest::Register::ESI) = 0x1234;
            }, guest::CallingConvention::Cdecl, 1);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 10);
            BJIT_CHECK(stop->Registers.ESI == 0x1234);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase s_TopAddress("A function bound near the top of the 4 GB is called indirectly", []
        {
            constexpr guest::Address Function = 0xFFFFFFC0;
            constexpr std::uint8_t code[] = {
                0xB8, 0xC0, 0xFF, 0xFF, 0xFF,       // mov eax, Function
                0xFF, 0xD0,                         // call eax
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(code);
            recompiler.BindFunction(Function, [](guest::CallFrame& frame)
            {
                frame.SetResult(7);
            }, guest::CallingConvention::Cdecl, 0);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 7);
        });

        const TestCase s_Fastcall("Fastcall arguments come from ECX, EDX and then the stack", []
        {
            constexpr std::uint8_t code[] = {
                0xB9, 0x02, 0x00, 0x00, 0x00,       // mov ecx, 2
                0xBA, 0x03, 0x00, 0x00, 0x00,       // mov edx, 3
                0x6A, 0x04,                         // push 4
                0xE8, 0x2F, 0x00, 0x00, 0x00,       // call function
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(code);
            recompiler.BindFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult64((std::uint64_t(frame.GetArgument(0)) << 32) | (frame.GetArgument(1) * 10 + frame.GetArgument(2)));
            }, guest::CallingConvention::Fastcall, 3);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 34);
            BJIT_CHECK(stop->Registers.EDX == 2);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase s_FallThrough("Code that runs straight into a bound address calls the host", []
        {
            constexpr std::uint8_t code[] = {
                0x90,                               // nop
                0x90,                               // nop
                0xF4,                               // bound: hlt, never run
            };
            guest::Machine recompiler = loadCode(code);
            recompiler.BindFunction(SyntheticXBE::TextAddress + 2, [](guest::CallFrame& frame)
            {
                frame.SetResult(42);
            }, guest::CallingConvention::Stdcall, 0);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 42);
        });

        const TestCase s_ExitThread("A host function can end the calling thread", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xF4,                               // hlt, never run
            };
            guest::Machine recompiler = loadCode(code);
            BJIT_CHECK(recompiler.BindKernelExport(1, [](guest::CallFrame& frame)
            {
                frame.ExitThread();
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);

            BJIT_CHECK(recompiler.UnbindKernelExport(1));
            const auto unbound = run(recompiler);
            BJIT_CHECK(unbound && unbound->Reason == guest::StopReason::KernelCall && unbound->KernelOrdinal == 1);
            BJIT_CHECK(recompiler.UnbindKernelExport(1).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(recompiler.BindKernelExport(0x200, {}, guest::CallingConvention::Stdcall, 0).error().Code == ErrorCode::InvalidArgument);
        });

        const TestCase s_KernelData("A kernel data export resolves to the bound address", []
        {
            constexpr std::uint8_t code[] = {
                0xA1, 0x14, 0x11, 0x01, 0x00,       // mov eax, [thunk of ordinal 49]
                0x8B, 0x00,                         // mov eax, [eax]
                0xC3,                               // ret
            };
            constexpr guest::Address data = SyntheticXBE::DataAddress + 0x80;
            guest::Machine recompiler = loadCode(code);
            guest::Store<std::uint32_t>(data, 0xCAFE);
            BJIT_CHECK(recompiler.BindKernelData(49, data));
            BJIT_CHECK(recompiler.BindKernelData(2, data).error().Code == ErrorCode::NotFound);
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit && stop->Registers.EAX == 0xCAFE);
        });

        const TestCase s_Threads("Guest threads run on host threads of their own", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(code);
            std::atomic<std::uint32_t> calls = 0;
            std::mutex mutex;
            std::vector<guest::StopInfo> stops;
            BJIT_CHECK(recompiler.SetExecutionCallbacks({
                .StopRequested = {},
                .ThreadStopped = [&](const guest::StopInfo& stop)
                {
                    std::scoped_lock lock(mutex);
                    stops.push_back(stop);
                },
            }));
            BJIT_CHECK(recompiler.BindKernelExport(1, [&](guest::CallFrame& frame)
            {
                BJIT_CHECK(guest::Machine::GetCurrentThread() == frame.GetThread());
                calls++;
            }, guest::CallingConvention::Stdcall, 0));

            const auto first = threadAt(recompiler, SyntheticXBE::TextAddress);
            const auto second = threadAt(recompiler, SyntheticXBE::TextAddress);
            if (!first || !second)
            {
                return;
            }
            const auto firstID = recompiler.StartThread(*first);
            const auto secondID = recompiler.StartThread(*second);
            BJIT_CHECK(firstID && secondID && *firstID != *secondID);
            const auto stop = recompiler.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(calls == 2);
            BJIT_CHECK(stops.size() == 2);
            BJIT_CHECK(guest::Machine::GetCurrentThread() == 0);
            BJIT_CHECK(recompiler.WaitForStop().error().Code == ErrorCode::NotFound);
        });

        const TestCase s_AbnormalStop("An abnormal stop ends the other threads", []
        {
            constexpr std::uint8_t code[] = {
                0xEB, 0xFE,                         // spin: jmp spin
                0xF4,                               // hlt
            };
            guest::Machine recompiler = loadCode(code);
            std::atomic<std::uint32_t> stopRequests = 0;
            std::atomic<std::uint32_t> terminated = 0;
            BJIT_CHECK(recompiler.SetExecutionCallbacks({
                .StopRequested = [&] { stopRequests++; },
                .ThreadStopped = [&](const guest::StopInfo& stop)
                {
                    terminated += stop.Reason == guest::StopReason::Terminated;
                },
            }));
            const auto spinning = threadAt(recompiler, SyntheticXBE::TextAddress);
            const auto halting = threadAt(recompiler, SyntheticXBE::TextAddress + 2);
            if (!spinning || !halting)
            {
                return;
            }
            BJIT_CHECK(recompiler.StartThread(*spinning));
            const auto haltingID = recompiler.StartThread(*halting);
            const auto stop = recompiler.WaitForStop();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::UnsupportedInstruction);
            BJIT_CHECK(stop && haltingID && stop->Thread == *haltingID);
            BJIT_CHECK(terminated == 1);
            BJIT_CHECK(stopRequests == 1);
            BJIT_CHECK(!recompiler.IsStopRequested());
        });

        const TestCase s_RequestStop("A host function can stop the guest", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xEB, 0xFE,                         // spin: jmp spin
            };
            guest::Machine recompiler = loadCode(code);
            std::optional<ErrorCode> startError;
            std::optional<ErrorCode> waitError;
            BJIT_CHECK(recompiler.BindKernelExport(1, [&](guest::CallFrame&)
            {
                recompiler.RequestStop();
                startError = recompiler.StartThread({ .EntryPoint = SyntheticXBE::TextAddress, .StackPointer = 0, .FSBase = 0 }).error().Code;
                waitError = recompiler.WaitForStop().error().Code;
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::Terminated);
            BJIT_CHECK(startError == ErrorCode::Running);
            BJIT_CHECK(waitError == ErrorCode::Running);
        });

        const TestCase s_GuestMemory("Guest memory is reserved, committed and released at guest addresses", []
        {
            guest::Machine recompiler;
            // 64 KB, a multiple of every host's reservation granularity, so the end is exact.
            auto base = recompiler.ReserveMemory(0x200000, 0x80000000, 0x10000);
            BJIT_CHECK(base);
            if (!base)
            {
                return;
            }
            BJIT_CHECK(*base >= 0x200000);
            BJIT_CHECK(recompiler.ReserveMemoryAt(*base, 0x1000).error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(recompiler.CommitMemory(*base + 0x1800, 0x10));
            guest::Store<std::uint32_t>(*base + 0x1800, 0x11223344);
            BJIT_CHECK(guest::Load<std::uint32_t>(*base + 0x1800) == 0x11223344);
            BJIT_CHECK(guest::Load<std::uint32_t>(*base + 0x1000) == 0);
            BJIT_CHECK(recompiler.DecommitMemory(*base + 0x1000, 0x1000));
            BJIT_CHECK(recompiler.CommitMemory(*base + 0x1000, 0x1000));
            BJIT_CHECK(guest::Load<std::uint32_t>(*base + 0x1800) == 0);
            BJIT_CHECK(recompiler.CommitMemory(*base + 0xF000, 0x2000).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(recompiler.ReleaseMemory(*base + 0x1000).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(recompiler.ReleaseMemory(*base));
            auto again = recompiler.ReserveMemoryAt(*base, 0x1000);
            BJIT_CHECK(again && *again == *base);
        });

        const TestCase s_MirroredMemory("Mirrored guest memory is one memory at two addresses", []
        {
            guest::Machine recompiler;
            constexpr guest::Address base = 0x40000000;
            constexpr guest::Address mirror = 0x50000000;
            auto reserved = recompiler.ReserveMirroredMemoryAt(base, mirror, 0x20000);
            BJIT_CHECK(reserved && *reserved == base);
            if (!reserved)
            {
                return;
            }
            BJIT_CHECK(recompiler.ReserveMemoryAt(mirror, 0x10000).error().Code == ErrorCode::AddressInUse);
            // Committed through the mirror, written through the base, read through both.
            BJIT_CHECK(recompiler.CommitMemory(mirror + 0x1000, 0x1000));
            guest::Store<std::uint32_t>(base + 0x1004, 0xCAFEF00D);
            BJIT_CHECK(guest::Load<std::uint32_t>(mirror + 0x1004) == 0xCAFEF00D);
            guest::Store<std::uint32_t>(mirror + 0x1008, 0x12345678);
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0x1008) == 0x12345678);
            // Decommitted pages come back zeroed at both addresses.
            BJIT_CHECK(recompiler.DecommitMemory(base + 0x1000, 0x1000));
            BJIT_CHECK(recompiler.CommitMemory(base + 0x1000, 0x1000));
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0x1004) == 0);
            BJIT_CHECK(guest::Load<std::uint32_t>(mirror + 0x1008) == 0);
            BJIT_CHECK(recompiler.ReleaseMemory(base));
            auto again = recompiler.ReserveMemoryAt(mirror, 0x10000);
            BJIT_CHECK(again && *again == mirror);
        });

        // The pages of written ranges, which hosts may split or merge differently.
        std::vector<guest::Address> pagesOf(const std::vector<guest::AddressRange>& written)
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

        const TestCase s_TrackedWrites("Writes to tracked guest memory are reported once, through either view", []
        {
            constexpr std::uint8_t code[] = {
                0xC7, 0x05, 0x04, 0x30, 0x00, 0x40, 0xDD, 0xCC, 0xBB, 0xAA, // mov dword [0x40003004], 0xAABBCCDD
                0xC7, 0x05, 0x08, 0x50, 0x00, 0x50, 0x01, 0x00, 0x00, 0x00, // mov dword [0x50005008], 1
                0xC3,                                                       // ret
            };
            guest::Machine recompiler = loadCode(code);
            constexpr guest::Address base = 0x40000000;
            constexpr guest::Address mirror = 0x50000000;
            BJIT_CHECK(recompiler.ReserveMirroredMemoryAt(base, mirror, 0x10000));
            BJIT_CHECK(recompiler.CommitMemory(base, 0x8000));
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(recompiler.TakeWrites(base, 0x8000, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(recompiler.TrackWrites(base, 0x10000));
            BJIT_CHECK(recompiler.TakeWrites(base, 0x8000, written));
            BJIT_CHECK(written.empty());

            // Host code, through each view.
            guest::Store<std::uint32_t>(base + 0x1000, 1);
            guest::Store<std::uint32_t>(mirror + 0x2000, 2);
            BJIT_CHECK(recompiler.TakeWrites(base, 0x8000, written));
            BJIT_CHECK((pagesOf(written) == std::vector<guest::Address>{ base + 0x1000, base + 0x2000 }));
            written.clear();
            BJIT_CHECK(recompiler.TakeWrites(base, 0x8000, written));
            BJIT_CHECK(written.empty());

            // Guest code, reported at the addresses of the view asked about.
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint32_t>(mirror + 0x3004) == 0xAABBCCDD);
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0x5008) == 1);
            BJIT_CHECK(recompiler.TakeWrites(mirror, 0x8000, written));
            BJIT_CHECK((pagesOf(written) == std::vector<guest::Address>{ mirror + 0x3000, mirror + 0x5000 }));
            written.clear();

            // Decommitting counts as writing, and pages stay tracked once committed again.
            BJIT_CHECK(recompiler.DecommitMemory(base + 0x6000, 0x1000));
            BJIT_CHECK(recompiler.CommitMemory(base + 0x6000, 0x1000));
            BJIT_CHECK(recompiler.TakeWrites(base, 0x8000, written));
            BJIT_CHECK(pagesOf(written) == std::vector<guest::Address>{ base + 0x6000 });
            written.clear();
            guest::Store<std::uint32_t>(base + 0x6000, 3);
            BJIT_CHECK(recompiler.TakeWrites(base, 0x8000, written));
            BJIT_CHECK(pagesOf(written) == std::vector<guest::Address>{ base + 0x6000 });
            BJIT_CHECK(recompiler.ReleaseMemory(base));
        });

        const TestCase s_TrackedWritesAcross("Write tracking spans reservations and skips what is not reserved", []
        {
            guest::Machine recompiler;
            constexpr guest::Address first = 0x60000000;
            constexpr guest::Address second = 0x60020000;
            constexpr guest::Address untracked = 0x60040000;
            for (const guest::Address base : { first, second, untracked })
            {
                BJIT_CHECK(recompiler.ReserveMemoryAt(base, 0x10000));
                BJIT_CHECK(recompiler.CommitMemory(base, 0x10000));
            }
            BJIT_CHECK(recompiler.TrackWrites(first, untracked - first));
            guest::Store<std::uint32_t>(first + 0xF000, 1);
            guest::Store<std::uint32_t>(second, 2);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(recompiler.TakeWrites(first, untracked - first, written));
            BJIT_CHECK((pagesOf(written) == std::vector<guest::Address>{ first + 0xF000, second }));
            written.clear();
            BJIT_CHECK(recompiler.TakeWrites(first, untracked - first + 0x1000, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(recompiler.TrackWrites(0x60010000, 0x1000).error().Code == ErrorCode::NotFound);
        });

        const TestCase s_StoresMarked("Guest stores mark the pages they write, and keep the flags", []
        {
            constexpr std::uint8_t code[] = {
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
            guest::Machine recompiler = loadCode(code);
            constexpr guest::Address base = 0x40000000;
            BJIT_CHECK(recompiler.ReserveMemoryAt(base, 0x10000));
            BJIT_CHECK(recompiler.CommitMemory(base, 0x10000));
            BJIT_CHECK(recompiler.TrackWrites(base, 0x10000));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint8_t>(base + 0xD004) == 1);
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0x4000) == base + 0x4000);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(recompiler.TakeWrites(base, 0x10000, written));
            // Exactly the pages written: fills from their first byte to their last, in either
            // direction, and single stores the pages of their first and last bytes.
            std::vector<guest::Address> expected;
            for (const guest::Address page : { 0x1000u, 0x4000u, 0x7000u, 0x8000u, 0xA000u, 0xB000u, 0xD000u, 0xE000u, 0xF000u })
            {
                expected.push_back(base + page);
            }
            BJIT_CHECK(pagesOf(written) == expected);
            written.clear();
            BJIT_CHECK(recompiler.TakeWrites(base, 0x10000, written));
            BJIT_CHECK(written.empty());
        });

        const TestCase s_StoresShareMarks("Stores through registers the block keeps share their marks, still exactly", []
        {
            constexpr std::uint8_t code[] = {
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
            guest::Machine recompiler = loadCode(code);
            constexpr guest::Address base = 0x40000000;
            BJIT_CHECK(recompiler.ReserveMemoryAt(base, 0x10000));
            BJIT_CHECK(recompiler.CommitMemory(base, 0x10000));
            BJIT_CHECK(recompiler.TrackWrites(base, 0x10000));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0x1FFC) == 0x11223344);
            BJIT_CHECK(guest::Load<std::uint8_t>(base + 0x3000) == 1);
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0xD000) == base + 0xB000);
            BJIT_CHECK(guest::Load<std::uint32_t>(base + 0xF004) == 0x11223344);
            std::vector<guest::AddressRange> written;
            BJIT_CHECK(recompiler.TakeWrites(base, 0x10000, written));
            std::vector<guest::Address> expected;
            for (const guest::Address page : { 0x1000u, 0x2000u, 0x3000u, 0x5000u, 0x7000u, 0x9000u, 0xB000u, 0xD000u, 0xF000u })
            {
                expected.push_back(base + page);
            }
            BJIT_CHECK(pagesOf(written) == expected);
        });

        // A guest function at s_FunctionAddress, after padding: EAX = [esp + 4] + [esp + 8] + ECX.
        std::vector<std::uint8_t> withSumFunction(std::span<const std::uint8_t> entry)
        {
            std::vector<std::uint8_t> code(entry.begin(), entry.end());
            code.resize(s_FunctionAddress - SyntheticXBE::TextAddress, 0x90);
            constexpr std::uint8_t function[] = {
                0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp + 4]
                0x03, 0x44, 0x24, 0x08,             // add eax, [esp + 8]
                0x01, 0xC8,                         // add eax, ecx
                0xBA, 0x99, 0x00, 0x00, 0x00,       // mov edx, 0x99
                0xC3,                               // ret
            };
            code.insert(code.end(), std::begin(function), std::end(function));
            return code;
        }

        const TestCase s_CallFromHost("A host thread that is no guest thread calls a guest function", []
        {
            constexpr std::uint8_t entry[] = { 0xC3 }; // ret
            const std::vector<std::uint8_t> code = withSumFunction(entry);
            guest::Machine recompiler = loadCode(code);
            constexpr std::uint32_t stack[] = { 3, 4 };
            constexpr guest::RegisterValue registers[] = { { guest::Register::ECX, 10 } };
            BJIT_CHECK(guest::Machine::GetCurrentThread() == 0);
            const guest::CallResult first = recompiler.Call(s_FunctionAddress, stack, registers);
            BJIT_CHECK(first.Status == guest::CallStatus::Returned && first.EAX == 17 && first.EDX == 0x99);
            const guest::ThreadID attached = guest::Machine::GetCurrentThread();
            BJIT_CHECK(attached != 0);
            // The thread stays attached for its later calls.
            const guest::CallResult second = recompiler.Call(s_FunctionAddress, stack);
            BJIT_CHECK(second.Status == guest::CallStatus::Returned && second.EAX == 7);
            BJIT_CHECK(guest::Machine::GetCurrentThread() == attached);
        });

        const TestCase s_CallFromOtherThreads("Host threads are attached by the kernel and detached as they exit", []
        {
            constexpr std::uint8_t entry[] = { 0xC3 }; // ret
            const std::vector<std::uint8_t> code = withSumFunction(entry);
            guest::Machine recompiler = loadCode(code);
            std::mutex mutex;
            std::vector<guest::ThreadID> attached;
            std::vector<guest::ThreadID> detached;
            BJIT_CHECK(recompiler.SetExecutionCallbacks({
                .ThreadAttached = [&](guest::ThreadID id) -> Result<guest::ThreadStart>
            {
                {
                    std::scoped_lock lock(mutex);
                    attached.push_back(id);
                }
                auto start = threadAt(recompiler, 0);
                if (!start)
                {
                    return fail(ErrorCode::OutOfMemory, "no stack");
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
                        const guest::CallResult result = recompiler.Call(s_FunctionAddress, stack);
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

        const TestCase s_CallFromHook("A hook's call into the guest keeps the thread's registers", []
        {
            constexpr std::uint8_t entry[] = {
                0xB8, 0x55, 0x00, 0x00, 0x00,       // mov eax, 0x55
                0xB9, 0x02, 0x00, 0x00, 0x00,       // mov ecx, 2
                0x90,                               // nop, hooked
                0x89, 0xC3,                         // mov ebx, eax
                0xC3,                               // ret
            };
            const std::vector<std::uint8_t> code = withSumFunction(entry);
            guest::Machine recompiler = loadCode(code);
            std::uint32_t called = 0;
            recompiler.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 10, [&](hook::InstructionContext&)
            {
                constexpr std::uint32_t stack[] = { 20, 30 };
                constexpr guest::RegisterValue registers[] = { { guest::Register::ECX, 100 } };
                const guest::CallResult result = recompiler.Call(s_FunctionAddress, stack, registers);
                called = result.Status == guest::CallStatus::Returned ? result.EAX : 0;
            });
            const auto stop = run(recompiler);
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
