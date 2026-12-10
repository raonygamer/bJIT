#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Recompiler.hpp>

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
        constexpr Address s_FunctionAddress = SyntheticXBE::TextAddress + 0x40;
        constexpr std::uint32_t s_ThreadMemorySize = 0x10000;

        Recompiler loadCode(std::span<const std::uint8_t> code)
        {
            Recompiler recompiler;
            BJIT_CHECK(recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(code)).value()));
            return recompiler;
        }

        std::optional<StopInfo> run(Recompiler& recompiler)
        {
            auto stop = tests::run(recompiler);
            BJIT_CHECK(stop);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        // Lays out a stack that returns to ThreadExitAddress, as a kernel would, with the
        // FS base at the bottom of the same reservation.
        std::optional<ThreadStart> threadAt(Recompiler& recompiler, Address entry)
        {
            auto base = recompiler.reserveGuestMemory(0x100000, 0x80000000, s_ThreadMemorySize);
            BJIT_CHECK(base);
            if (!base || !recompiler.commitGuestMemory(*base, s_ThreadMemorySize))
            {
                return std::nullopt;
            }
            const Address stackPointer = *base + s_ThreadMemorySize - 4;
            store(stackPointer, ThreadExitAddress);
            return ThreadStart{ .EntryPoint = entry, .StackPointer = stackPointer, .FSBase = *base };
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
            Recompiler recompiler = loadCode(code);
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                frame.returns(frame.argument(0) * 10 + frame.argument(1));
            }, CallingConvention::Stdcall, 2));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 43);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        // 2 on the guest's x87 across a call to the export, stored to EBX.
        constexpr std::uint8_t s_StackAcrossCall[] = {
            0xD9, 0xE8,                         // fld1
            0xD9, 0xE8,                         // fld1
            0xDE, 0xC1,                         // faddp st1, st0
            0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
            0x50,                               // push eax
            0xDB, 0x1C, 0x24,                   // fistp [esp]
            0x5B,                               // pop ebx
            0xC3,                               // ret
        };

        const TestCase s_LeavesX87("A host function that declares it leaves the x87 alone has the guest's x87 stack kept across its call", []
        {
            Recompiler recompiler = loadCode(s_StackAcrossCall);
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                frame.returns(7);
            }, CallingConvention::Stdcall, 0, HostTraits{ .X87 = X87Use::Leaves }));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 2);
        });

        const TestCase s_RunsX87Original("A hook that declares it leaves the x87 alone runs the guest's function that returns on the x87", []
        {
            constexpr std::uint8_t code[] = {
                0xE8, 0x06, 0x00, 0x00, 0x00, // call the function, 6 bytes on
                0x50,                         // push eax
                0xDB, 0x1C, 0x24,             // fistp [esp]
                0x5B,                         // pop ebx
                0xC3,                         // ret
                0xD9, 0xE8,                   // fld1
                0xD9, 0xE8,                   // fld1
                0xDE, 0xC1,                   // faddp st1, st0
                0xC3,                         // ret
            };
            Recompiler recompiler = loadCode(code);
            static_cast<void>(recompiler.hookManager().hookFunction(SyntheticXBE::TextAddress + 11, [](CallFrame& frame)
            {
                static_cast<void>(frame.callOriginal());
                static_cast<void>(frame.callOriginal());
            }, CallingConvention::Cdecl, 0, HostTraits{ .X87 = X87Use::Leaves }));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            // Twice: the second 2 the guest's, the first under it.
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 2);
        });

#if defined(__x86_64__) && !defined(NDEBUG)
        const TestCase s_ChangesX87("A debug build stops the thread where a host function that declares it leaves the x87 alone changed it with the guest's stack in it", []
        {
            Recompiler recompiler = loadCode(s_StackAcrossCall);
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                // The guest's top, 2, made pi, the stack as deep as it was. Not by its
                // last instruction's address alone: the check leaves that out, see
                // Dispatcher::keptResidentStack.
                asm volatile("fldpi\n\tfstp %%st(1)" ::: "st");
                frame.returns(7);
            }, CallingConvention::Stdcall, 0, HostTraits{ .X87 = X87Use::Leaves }));
            // Where the guest's stack is in the host's: in directly translated code, and in
            // lowered code that keeps it there.
            const bool resident = executionMode() == ExecutionMode::Lowered && (loweringOptimizations() & static_cast<LoweringOptimizations>(LoweringOptimization::Resident)) != 0;
            const bool held = resident || executionMode() == ExecutionMode::Translated;
            // Run outside the checksums: its end is the mode's.
            const auto stop = recompiler.run();
            BJIT_CHECK(stop.has_value() != held);
            BJIT_CHECK(!stop || stop->Registers.EBX == 2);
        });
#endif

#if defined(__x86_64__)
        // Fills the x87's whole stack and empties it again: where it did not find it empty,
        // the stack overflows, and what was in it is lost.
        void fillX87()
        {
            asm volatile(
                "fld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\t"
                "fstp %%st(0)\n\tfstp %%st(0)\n\tfstp %%st(0)\n\tfstp %%st(0)\n\t"
                "fstp %%st(0)\n\tfstp %%st(0)\n\tfstp %%st(0)\n\tfstp %%st(0)"
                ::: "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)");
        }

        const TestCase s_ArbitraryX87("A host function that declares nothing of the x87 finds it empty, and has the guest's x87 stack kept across its call", []
        {
            Recompiler recompiler = loadCode(s_StackAcrossCall);
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                fillX87();
                frame.returns(7);
            }, CallingConvention::Stdcall, 0));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 2);
        });

        const TestCase s_ArbitraryX87Hook("An instruction hook that declares nothing of the x87 finds it empty, with the guest's stack live there", []
        {
            Recompiler recompiler = loadCode(s_StackAcrossCall);
            // At faddp, with two values on the guest's stack.
            static_cast<void>(recompiler.hookManager().hookInstruction(SyntheticXBE::TextAddress + 4, [](InstructionContext&)
            {
                fillX87();
            }));
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                frame.returns(7);
            }, CallingConvention::Stdcall, 0, HostTraits{ .X87 = X87Use::Leaves }));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 2);
        });

        const TestCase s_ArbitraryX87Nested("A hook that declares nothing of the x87 runs the guest's function with the guest's stack, and finds its own x87 as it left it", []
        {
            constexpr std::uint8_t code[] = {
                0xD9, 0xE8,                   // fld1
                0xE8, 0x08, 0x00, 0x00, 0x00, // call the function, 8 bytes on
                0xDE, 0xC1,                   // faddp st1, st0
                0x50,                         // push eax
                0xDB, 0x1C, 0x24,             // fistp [esp]
                0x5B,                         // pop ebx
                0xC3,                         // ret
                0xD9, 0xE8,                   // fld1
                0xD9, 0xE8,                   // fld1
                0xDE, 0xC1,                   // faddp st1, st0
                0xC3,                         // ret
            };
            Recompiler recompiler = loadCode(code);
            static_cast<void>(recompiler.hookManager().hookFunction(SyntheticXBE::TextAddress + 15, [](CallFrame& frame)
            {
                // One of its own on the x87 across the guest's call, as host code may keep.
                double kept = 0;
                asm volatile("fld1\n\tfadd %%st(0), %%st(0)" ::: "st");
                static_cast<void>(frame.callOriginal());
                asm volatile("fstpl %0" : "=m"(kept) :: "st");
                BJIT_CHECK(kept == 2.0);
                fillX87();
            }, CallingConvention::Cdecl, 0));
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            // 1 below, and the function's 2.
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 3);
        });

        const TestCase s_GuestX87("Host code that reads the guest's x87 state finds its stack in the context, and stops the thread where the mode has none there", []
        {
            Recompiler recompiler = loadCode(s_StackAcrossCall);
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                frame.returns(7);
            }, CallingConvention::Stdcall, 0, HostTraits{ .X87 = X87Use::Guest }));
            // Run outside the checksums: its end is the mode's.
            const auto stop = recompiler.run();
            BJIT_CHECK(stop.has_value() != (executionMode() == ExecutionMode::Translated));
            BJIT_CHECK(!stop || stop->Registers.EBX == 2);
        });
#endif

        const TestCase s_Cdecl("A bound guest function leaves cdecl arguments to the caller", []
        {
            constexpr std::uint8_t code[] = {
                0x6A, 0x05,                         // push 5
                0xE8, 0x39, 0x00, 0x00, 0x00,       // call function
                0x83, 0xC4, 0x04,                   // add esp, 4
                0xC3,                               // ret
            };
            Recompiler recompiler = loadCode(code);
            recompiler.bindFunction(s_FunctionAddress, [](CallFrame& frame)
            {
                frame.returns(frame.argument(0) * 2);
                frame.registerValue(Register::ESI) = 0x1234;
            }, CallingConvention::Cdecl, 1);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 10);
            BJIT_CHECK(stop->Registers.ESI == 0x1234);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase s_TopAddress("A function bound near the top of the 4 GB is called indirectly", []
        {
            constexpr Address Function = 0xFFFFFFC0;
            constexpr std::uint8_t code[] = {
                0xB8, 0xC0, 0xFF, 0xFF, 0xFF,       // mov eax, Function
                0xFF, 0xD0,                         // call eax
                0xC3,                               // ret
            };
            Recompiler recompiler = loadCode(code);
            recompiler.bindFunction(Function, [](CallFrame& frame)
            {
                frame.returns(7);
            }, CallingConvention::Cdecl, 0);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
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
            Recompiler recompiler = loadCode(code);
            recompiler.bindFunction(s_FunctionAddress, [](CallFrame& frame)
            {
                frame.returns64((std::uint64_t(frame.argument(0)) << 32) | (frame.argument(1) * 10 + frame.argument(2)));
            }, CallingConvention::Fastcall, 3);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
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
            Recompiler recompiler = loadCode(code);
            recompiler.bindFunction(SyntheticXBE::TextAddress + 2, [](CallFrame& frame)
            {
                frame.returns(42);
            }, CallingConvention::Stdcall, 0);
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 42);
        });

        const TestCase s_ExitThread("A host function can end the calling thread", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xF4,                               // hlt, never run
            };
            Recompiler recompiler = loadCode(code);
            BJIT_CHECK(recompiler.bindKernelExport(1, [](CallFrame& frame)
            {
                frame.exitThread();
            }, CallingConvention::Stdcall, 0));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);

            BJIT_CHECK(recompiler.unbindKernelExport(1));
            const auto unbound = run(recompiler);
            BJIT_CHECK(unbound && unbound->Reason == StopReason::KernelCall && unbound->KernelOrdinal == 1);
            BJIT_CHECK(recompiler.unbindKernelExport(1).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(recompiler.bindKernelExport(0x200, {}, CallingConvention::Stdcall, 0).error().Code == ErrorCode::InvalidArgument);
        });

        const TestCase s_KernelData("A kernel data export resolves to the bound address", []
        {
            constexpr std::uint8_t code[] = {
                0xA1, 0x14, 0x11, 0x01, 0x00,       // mov eax, [thunk of ordinal 49]
                0x8B, 0x00,                         // mov eax, [eax]
                0xC3,                               // ret
            };
            constexpr Address data = SyntheticXBE::DataAddress + 0x80;
            Recompiler recompiler = loadCode(code);
            store<std::uint32_t>(data, 0xCAFE);
            BJIT_CHECK(recompiler.bindKernelData(49, data));
            BJIT_CHECK(recompiler.bindKernelData(2, data).error().Code == ErrorCode::NotFound);
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit && stop->Registers.EAX == 0xCAFE);
        });

        const TestCase s_Threads("Guest threads run on host threads of their own", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xC3,                               // ret
            };
            Recompiler recompiler = loadCode(code);
            std::atomic<std::uint32_t> calls = 0;
            std::mutex mutex;
            std::vector<StopInfo> stops;
            BJIT_CHECK(recompiler.setExecutionCallbacks({
                .StopRequested = {},
                .ThreadStopped = [&](const StopInfo& stop)
                {
                    std::scoped_lock lock(mutex);
                    stops.push_back(stop);
                },
            }));
            BJIT_CHECK(recompiler.bindKernelExport(1, [&](CallFrame& frame)
            {
                BJIT_CHECK(Recompiler::currentThread() == frame.thread());
                calls++;
            }, CallingConvention::Stdcall, 0));

            const auto first = threadAt(recompiler, SyntheticXBE::TextAddress);
            const auto second = threadAt(recompiler, SyntheticXBE::TextAddress);
            if (!first || !second)
            {
                return;
            }
            const auto firstID = recompiler.startThread(*first);
            const auto secondID = recompiler.startThread(*second);
            BJIT_CHECK(firstID && secondID && *firstID != *secondID);
            const auto stop = recompiler.waitForStop();
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(calls == 2);
            BJIT_CHECK(stops.size() == 2);
            BJIT_CHECK(Recompiler::currentThread() == 0);
            BJIT_CHECK(recompiler.waitForStop().error().Code == ErrorCode::NotFound);
        });

        const TestCase s_AbnormalStop("An abnormal stop ends the other threads", []
        {
            constexpr std::uint8_t code[] = {
                0xEB, 0xFE,                         // spin: jmp spin
                0xF4,                               // hlt
            };
            Recompiler recompiler = loadCode(code);
            std::atomic<std::uint32_t> stopRequests = 0;
            std::atomic<std::uint32_t> terminated = 0;
            BJIT_CHECK(recompiler.setExecutionCallbacks({
                .StopRequested = [&] { stopRequests++; },
                .ThreadStopped = [&](const StopInfo& stop)
                {
                    terminated += stop.Reason == StopReason::Terminated;
                },
            }));
            const auto spinning = threadAt(recompiler, SyntheticXBE::TextAddress);
            const auto halting = threadAt(recompiler, SyntheticXBE::TextAddress + 2);
            if (!spinning || !halting)
            {
                return;
            }
            BJIT_CHECK(recompiler.startThread(*spinning));
            const auto haltingID = recompiler.startThread(*halting);
            const auto stop = recompiler.waitForStop();
            BJIT_CHECK(stop && stop->Reason == StopReason::UnsupportedInstruction);
            BJIT_CHECK(stop && haltingID && stop->Thread == *haltingID);
            BJIT_CHECK(terminated == 1);
            BJIT_CHECK(stopRequests == 1);
            BJIT_CHECK(!recompiler.stopRequested());
        });

        const TestCase s_RequestStop("A host function can stop the guest", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xEB, 0xFE,                         // spin: jmp spin
            };
            Recompiler recompiler = loadCode(code);
            std::optional<ErrorCode> startError;
            std::optional<ErrorCode> waitError;
            BJIT_CHECK(recompiler.bindKernelExport(1, [&](CallFrame&)
            {
                recompiler.requestStop();
                startError = recompiler.startThread({ .EntryPoint = SyntheticXBE::TextAddress, .StackPointer = 0, .FSBase = 0 }).error().Code;
                waitError = recompiler.waitForStop().error().Code;
            }, CallingConvention::Stdcall, 0));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::Terminated);
            BJIT_CHECK(startError == ErrorCode::Running);
            BJIT_CHECK(waitError == ErrorCode::Running);
        });

        const TestCase s_GuestMemory("Guest memory is reserved, committed and released at guest addresses", []
        {
            Recompiler recompiler;
            // 64 KB, a multiple of every host's reservation granularity, so the end is exact.
            auto base = recompiler.reserveGuestMemory(0x200000, 0x80000000, 0x10000);
            BJIT_CHECK(base);
            if (!base)
            {
                return;
            }
            BJIT_CHECK(*base >= 0x200000);
            BJIT_CHECK(recompiler.reserveGuestMemoryAt(*base, 0x1000).error().Code == ErrorCode::AddressInUse);
            BJIT_CHECK(recompiler.commitGuestMemory(*base + 0x1800, 0x10));
            store<std::uint32_t>(*base + 0x1800, 0x11223344);
            BJIT_CHECK(load<std::uint32_t>(*base + 0x1800) == 0x11223344);
            BJIT_CHECK(load<std::uint32_t>(*base + 0x1000) == 0);
            BJIT_CHECK(recompiler.decommitGuestMemory(*base + 0x1000, 0x1000));
            BJIT_CHECK(recompiler.commitGuestMemory(*base + 0x1000, 0x1000));
            BJIT_CHECK(load<std::uint32_t>(*base + 0x1800) == 0);
            BJIT_CHECK(recompiler.commitGuestMemory(*base + 0xF000, 0x2000).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(recompiler.releaseGuestMemory(*base + 0x1000).error().Code == ErrorCode::NotFound);
            BJIT_CHECK(recompiler.releaseGuestMemory(*base));
            auto again = recompiler.reserveGuestMemoryAt(*base, 0x1000);
            BJIT_CHECK(again && *again == *base);
        });

        const TestCase s_MirroredMemory("Mirrored guest memory is one memory at two addresses", []
        {
            Recompiler recompiler;
            constexpr Address base = 0x40000000;
            constexpr Address mirror = 0x50000000;
            auto reserved = recompiler.reserveMirroredGuestMemoryAt(base, mirror, 0x20000);
            BJIT_CHECK(reserved && *reserved == base);
            if (!reserved)
            {
                return;
            }
            BJIT_CHECK(recompiler.reserveGuestMemoryAt(mirror, 0x10000).error().Code == ErrorCode::AddressInUse);
            // Committed through the mirror, written through the base, read through both.
            BJIT_CHECK(recompiler.commitGuestMemory(mirror + 0x1000, 0x1000));
            store<std::uint32_t>(base + 0x1004, 0xCAFEF00D);
            BJIT_CHECK(load<std::uint32_t>(mirror + 0x1004) == 0xCAFEF00D);
            store<std::uint32_t>(mirror + 0x1008, 0x12345678);
            BJIT_CHECK(load<std::uint32_t>(base + 0x1008) == 0x12345678);
            // Decommitted pages come back zeroed at both addresses.
            BJIT_CHECK(recompiler.decommitGuestMemory(base + 0x1000, 0x1000));
            BJIT_CHECK(recompiler.commitGuestMemory(base + 0x1000, 0x1000));
            BJIT_CHECK(load<std::uint32_t>(base + 0x1004) == 0);
            BJIT_CHECK(load<std::uint32_t>(mirror + 0x1008) == 0);
            BJIT_CHECK(recompiler.releaseGuestMemory(base));
            auto again = recompiler.reserveGuestMemoryAt(mirror, 0x10000);
            BJIT_CHECK(again && *again == mirror);
        });

        // The pages of written ranges, which hosts may split or merge differently.
        std::vector<Address> pagesOf(const std::vector<AddressRange>& written)
        {
            std::vector<Address> pages;
            for (const AddressRange& range : written)
            {
                for (Address page = range.Start; page < range.Start + range.Size; page += 0x1000)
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
            Recompiler recompiler = loadCode(code);
            constexpr Address base = 0x40000000;
            constexpr Address mirror = 0x50000000;
            BJIT_CHECK(recompiler.reserveMirroredGuestMemoryAt(base, mirror, 0x10000));
            BJIT_CHECK(recompiler.commitGuestMemory(base, 0x8000));
            std::vector<AddressRange> written;
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x8000, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(recompiler.trackGuestWrites(base, 0x10000));
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x8000, written));
            BJIT_CHECK(written.empty());

            // Host code, through each view.
            store<std::uint32_t>(base + 0x1000, 1);
            store<std::uint32_t>(mirror + 0x2000, 2);
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x8000, written));
            BJIT_CHECK((pagesOf(written) == std::vector<Address>{ base + 0x1000, base + 0x2000 }));
            written.clear();
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x8000, written));
            BJIT_CHECK(written.empty());

            // Guest code, reported at the addresses of the view asked about.
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(load<std::uint32_t>(mirror + 0x3004) == 0xAABBCCDD);
            BJIT_CHECK(load<std::uint32_t>(base + 0x5008) == 1);
            BJIT_CHECK(recompiler.takeGuestWrites(mirror, 0x8000, written));
            BJIT_CHECK((pagesOf(written) == std::vector<Address>{ mirror + 0x3000, mirror + 0x5000 }));
            written.clear();

            // Decommitting counts as writing, and pages stay tracked once committed again.
            BJIT_CHECK(recompiler.decommitGuestMemory(base + 0x6000, 0x1000));
            BJIT_CHECK(recompiler.commitGuestMemory(base + 0x6000, 0x1000));
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x8000, written));
            BJIT_CHECK(pagesOf(written) == std::vector<Address>{ base + 0x6000 });
            written.clear();
            store<std::uint32_t>(base + 0x6000, 3);
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x8000, written));
            BJIT_CHECK(pagesOf(written) == std::vector<Address>{ base + 0x6000 });
            BJIT_CHECK(recompiler.releaseGuestMemory(base));
        });

        const TestCase s_TrackedWritesAcross("Write tracking spans reservations and skips what is not reserved", []
        {
            Recompiler recompiler;
            constexpr Address first = 0x60000000;
            constexpr Address second = 0x60020000;
            constexpr Address untracked = 0x60040000;
            for (const Address base : { first, second, untracked })
            {
                BJIT_CHECK(recompiler.reserveGuestMemoryAt(base, 0x10000));
                BJIT_CHECK(recompiler.commitGuestMemory(base, 0x10000));
            }
            BJIT_CHECK(recompiler.trackGuestWrites(first, untracked - first));
            store<std::uint32_t>(first + 0xF000, 1);
            store<std::uint32_t>(second, 2);
            std::vector<AddressRange> written;
            BJIT_CHECK(recompiler.takeGuestWrites(first, untracked - first, written));
            BJIT_CHECK((pagesOf(written) == std::vector<Address>{ first + 0xF000, second }));
            written.clear();
            BJIT_CHECK(recompiler.takeGuestWrites(first, untracked - first + 0x1000, written).error().Code == ErrorCode::Unsupported);
            BJIT_CHECK(recompiler.trackGuestWrites(0x60010000, 0x1000).error().Code == ErrorCode::NotFound);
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
            Recompiler recompiler = loadCode(code);
            constexpr Address base = 0x40000000;
            BJIT_CHECK(recompiler.reserveGuestMemoryAt(base, 0x10000));
            BJIT_CHECK(recompiler.commitGuestMemory(base, 0x10000));
            BJIT_CHECK(recompiler.trackGuestWrites(base, 0x10000));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(load<std::uint8_t>(base + 0xD004) == 1);
            BJIT_CHECK(load<std::uint32_t>(base + 0x4000) == base + 0x4000);
            std::vector<AddressRange> written;
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x10000, written));
            // Exactly the pages written: fills from their first byte to their last, in either
            // direction, and single stores the pages of their first and last bytes.
            std::vector<Address> expected;
            for (const Address page : { 0x1000u, 0x4000u, 0x7000u, 0x8000u, 0xA000u, 0xB000u, 0xD000u, 0xE000u, 0xF000u })
            {
                expected.push_back(base + page);
            }
            BJIT_CHECK(pagesOf(written) == expected);
            written.clear();
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x10000, written));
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
            Recompiler recompiler = loadCode(code);
            constexpr Address base = 0x40000000;
            BJIT_CHECK(recompiler.reserveGuestMemoryAt(base, 0x10000));
            BJIT_CHECK(recompiler.commitGuestMemory(base, 0x10000));
            BJIT_CHECK(recompiler.trackGuestWrites(base, 0x10000));
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(load<std::uint32_t>(base + 0x1FFC) == 0x11223344);
            BJIT_CHECK(load<std::uint8_t>(base + 0x3000) == 1);
            BJIT_CHECK(load<std::uint32_t>(base + 0xD000) == base + 0xB000);
            BJIT_CHECK(load<std::uint32_t>(base + 0xF004) == 0x11223344);
            std::vector<AddressRange> written;
            BJIT_CHECK(recompiler.takeGuestWrites(base, 0x10000, written));
            std::vector<Address> expected;
            for (const Address page : { 0x1000u, 0x2000u, 0x3000u, 0x5000u, 0x7000u, 0x9000u, 0xB000u, 0xD000u, 0xF000u })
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
            Recompiler recompiler = loadCode(code);
            constexpr std::uint32_t stack[] = { 3, 4 };
            constexpr RegisterValue registers[] = { { Register::ECX, 10 } };
            BJIT_CHECK(Recompiler::currentThread() == 0);
            const GuestCallResult first = recompiler.call(s_FunctionAddress, stack, registers);
            BJIT_CHECK(first.Status == GuestCallStatus::Returned && first.EAX == 17 && first.EDX == 0x99);
            const ThreadID attached = Recompiler::currentThread();
            BJIT_CHECK(attached != 0);
            // The thread stays attached for its later calls.
            const GuestCallResult second = recompiler.call(s_FunctionAddress, stack);
            BJIT_CHECK(second.Status == GuestCallStatus::Returned && second.EAX == 7);
            BJIT_CHECK(Recompiler::currentThread() == attached);
        });

        const TestCase s_CallFromOtherThreads("Host threads are attached by the kernel and detached as they exit", []
        {
            constexpr std::uint8_t entry[] = { 0xC3 }; // ret
            const std::vector<std::uint8_t> code = withSumFunction(entry);
            Recompiler recompiler = loadCode(code);
            std::mutex mutex;
            std::vector<ThreadID> attached;
            std::vector<ThreadID> detached;
            BJIT_CHECK(recompiler.setExecutionCallbacks({
                .ThreadAttached = [&](ThreadID id) -> Result<ThreadStart>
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
                .ThreadDetached = [&](ThreadID id)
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
                        const GuestCallResult result = recompiler.call(s_FunctionAddress, stack);
                        if (result.Status == GuestCallStatus::Returned && result.EAX == index + 1)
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
            Recompiler recompiler = loadCode(code);
            std::uint32_t called = 0;
            recompiler.hookManager().hookInstruction(SyntheticXBE::TextAddress + 10, [&](InstructionContext&)
            {
                constexpr std::uint32_t stack[] = { 20, 30 };
                constexpr RegisterValue registers[] = { { Register::ECX, 100 } };
                const GuestCallResult result = recompiler.call(s_FunctionAddress, stack, registers);
                called = result.Status == GuestCallStatus::Returned ? result.EAX : 0;
            });
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(called == 150);
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 0x55);
            BJIT_CHECK(stop->Registers.ECX == 2);
        });
    }
}

// clang-format on
