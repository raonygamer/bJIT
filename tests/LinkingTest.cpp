#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <thread>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Loads code as the entry point of a synthetic image and runs it; with @p stopAfter,
        /// requests a stop from another thread after that long.
        ///
        /// @param code The machine code.
        /// @param stopAfter How long the run goes on before a stop is requested, if at all.
        /// @return Where the run stopped, or nothing where the image did not load or the run
        ///         failed, which is recorded as a failed check.
        std::optional<guest::StopInfo> Run(std::span<const std::uint8_t> code, std::optional<std::chrono::milliseconds> stopAfter = std::nullopt)
        {
            guest::Machine machine;
            auto loaded = machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(code)).value());
            BJIT_CHECK(loaded);
            if (!loaded)
            {
                return std::nullopt;
            }
            std::jthread stopper;
            if (stopAfter)
            {
                stopper = std::jthread([&machine, delay = *stopAfter]
                {
                    std::this_thread::sleep_for(delay);
                    machine.RequestStop();
                });
            }
            auto stop = machine.Run();
            BJIT_CHECK(stop);
            if (!stop)
            {
                return std::nullopt;
            }
            return *stop;
        }

        const TestCase LinkedCalls("Linked blocks and indirect branches run a hot loop of calls", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0xA0, 0x86, 0x01, 0x00, // mov ecx, 100000
                0xE8, 0x07, 0x00, 0x00, 0x00, // again: call add
                0x49,                         // dec ecx
                0x75, 0xF8,                   // jnz again
                0x89, 0xC3,                   // mov ebx, eax
                0xC3,                         // ret
                0x90,                         // nop
                0x83, 0xC0, 0x03,             // add: add eax, 3
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 300000);
            BJIT_CHECK(stop->Registers.EBX == 300000);
            BJIT_CHECK(stop->Registers.ECX == 0);
        });

        const TestCase SharedDestination("Two calls and a tail jump to one target keep separate returns", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xE8, 0x08, 0x00, 0x00, 0x00, // call bump
                0xE8, 0x03, 0x00, 0x00, 0x00, // call bump
                0xEB, 0x01,                   // jmp bump
                0xCC,                         // int3
                0x40,                         // bump: inc eax
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 3);
            BJIT_CHECK(stop && stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase FlagsAcrossReturn("A call's return keeps the flags the function left", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xDB,                   // xor ebx, ebx
                0xB9, 0x03, 0x00, 0x00, 0x00, // mov ecx, 3
                0xE8, 0x0E, 0x00, 0x00, 0x00, // again: call carry
                0x73, 0x01,                   // jnc +1
                0x43,                         // inc ebx
                0xE8, 0x0B, 0x00, 0x00, 0x00, // call clear
                0x72, 0x01,                   // jc +1
                0x43,                         // inc ebx
                0xE2, 0xEE,                   // loop again
                0xC3,                         // ret
                0xF9,                         // carry: stc
                0xC3,                         // ret
                0x90, 0x90, 0x90,             // nop
                0xF8,                         // clear: clc
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 6);
        });

        // As the C runtime's sin and cos do: one function returns a test in ZF, and the next
        // one called branches on it, or code after a function that leaves the flags does.
        const TestCase FlagsIntoCall("Flags a call returns reach the function called next, and code past one that leaves them", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xDB,                   // xor ebx, ebx
                0xB9, 0x03, 0x00, 0x00, 0x00, // mov ecx, 3
                0xE8, 0x15, 0x00, 0x00, 0x00, // again: call clear
                0xE8, 0x14, 0x00, 0x00, 0x00, // call branch
                0xE8, 0x0B, 0x00, 0x00, 0x00, // call clear
                0xE8, 0x0E, 0x00, 0x00, 0x00, // call leave
                0x74, 0x01,                   // jz +1
                0x43,                         // inc ebx
                0xE2, 0xE7,                   // loop again
                0xC3,                         // ret
                0x83, 0xC8, 0x01,             // clear: or eax, 1, which clears ZF
                0xC3,                         // ret
                0x74, 0x01,                   // branch: jz +1
                0x43,                         // inc ebx
                0xC3,                         // ret
                0xC3,                         // leave: ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 6);
        });

        const TestCase ReturnWritingFlags("A call followed by code that writes the flags first returns into its block", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0x31, 0xF6,                   // xor esi, esi
                0xB9, 0xE8, 0x03, 0x00, 0x00, // mov ecx, 1000
                0xE8, 0x07, 0x00, 0x00, 0x00, // again: call add
                0x83, 0xC6, 0x01,             // add esi, 1, which writes every flag
                0x49,                         // dec ecx
                0x75, 0xF5,                   // jnz again
                0xC3,                         // ret
                0x83, 0xC0, 0x01,             // add: add eax, 1
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 1000);
            BJIT_CHECK(stop->Registers.ESI == 1000);
            BJIT_CHECK(stop->Registers.ECX == 0);
        });

        const TestCase CountdownFlags("A linked countdown keeps carry and exposes the final DEC flags", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x00, 0x01, 0x00, 0x00, // mov ecx, 256
                0xF9,                         // stc
                0x49,                         // again: dec ecx
                0x75, 0xFD,                   // jnz again
                0x9C,                         // pushfd
                0x58,                         // pop eax
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.ECX == 0);
            BJIT_CHECK(stop && (stop->Registers.EAX & 0x8D5) == 0x45);
        });

        const TestCase CountdownReadsFlags("A loop reading parity sees the preceding DEC", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x05, 0x00, 0x00, 0x00, // mov ecx, 5
                0x31, 0xC0,                   // xor eax, eax
                0x0F, 0x9A, 0xC0,             // again: setp al
                0x49,                         // dec ecx
                0x75, 0xFA,                   // jnz again
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 0);
        });

        const TestCase StopCountdown("A stop request breaks a linked countdown and restores its flags", []
        {
            constexpr std::uint8_t Code[] = {
                0xF9,                         // stc
                0xB9, 0x02, 0x00, 0x00, 0x00, // again: mov ecx, 2
                0x49,                         // dec ecx
                0x75, 0xF8,                   // jnz again
                0xC3,                         // ret
            };
            const auto stop = Run(Code, std::chrono::milliseconds(100));
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::Terminated);
            BJIT_CHECK(stop && stop->Registers.ECX == 1);
            BJIT_CHECK(stop && (stop->Registers.EFLAGS & 0x8D5) == 1);
        });

        const TestCase StopLinkedLoop("A stop request ends a thread looping in a linked block", []
        {
            constexpr std::uint8_t Code[] = {
                0xEB, 0xFE, // jmp $
            };
            const auto stop = Run(Code, std::chrono::milliseconds(100));
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::Terminated);
        });

        const TestCase StopIndirectLoop("A stop request ends a thread looping through indirect branches", []
        {
            constexpr std::uint8_t Code[] = {
                0xE8, 0x00, 0x00, 0x00, 0x00, // call next
                0x58,                         // next: pop eax
                0x83, 0xC0, 0x04,             // add eax, 4
                0x50,                         // spin: push eax
                0xC3,                         // ret
            };
            const auto stop = Run(Code, std::chrono::milliseconds(100));
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::Terminated);
        });
        const TestCase CallsThatDoNotReturn("Calls that never return run out of host stack and go on", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x80, 0x84, 0x1E, 0x00, // mov ecx, 2000000
                0xE8, 0x09, 0x00, 0x00, 0x00, // again: call leak
                0x49,                         // back: dec ecx
                0x75, 0xF8,                   // jnz again
                0xBB, 0x01, 0x00, 0x00, 0x00, // mov ebx, 1
                0xC3,                         // ret
                0x83, 0xC4, 0x04,             // leak: add esp, 4
                0xEB, 0xF2,                   // jmp back
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 1);
            BJIT_CHECK(stop->Registers.ECX == 0);
        });

        const TestCase UnmatchedReturn("A return without a call preserves ECX and carry through the sentinel", []
        {
            static_assert(SyntheticXBE::TextAddress == 0x11000);
            constexpr std::uint8_t Code[] = {
                0xB9, 0x29, 0x00, 0x00, 0x00, // mov ecx, 41
                0x68, 0x0C, 0x10, 0x01, 0x00, // push target
                0xF9,                         // stc
                0xC3,                         // ret
                0x89, 0xC8,                   // target: mov eax, ecx
                0x83, 0xD0, 0x00,             // adc eax, 0
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 42);
        });

        const TestCase RewrittenReturn("A Function that changes its return address returns there", []
        {
            constexpr std::uint8_t Code[] = {
                0xE8, 0x0C, 0x00, 0x00, 0x00,                   // call Function
                0xB8, 0x01, 0x00, 0x00, 0x00,                   // mov eax, 1
                0xC3,                                           // ret
                0xB8, 0x02, 0x00, 0x00, 0x00,                   // other: mov eax, 2
                0xC3,                                           // ret
                0xC7, 0x04, 0x24, 0x0B, 0x10, 0x01, 0x00,       // Function: mov dword [esp], other
                0xC3,                                           // ret
            };
            static_assert(SyntheticXBE::TextAddress == 0x11000);
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 2);
        });

        const TestCase GuardedCalls("Both paths between calls return to the outer caller", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0x31, 0xDB,                   // xor ebx, ebx
                0xB9, 0x20, 0x00, 0x00, 0x00, // mov ecx, 32
                0xE8, 0x05, 0x00, 0x00, 0x00, // again: call wrapper
                0x43,                         // inc ebx
                0x49,                         // dec ecx
                0x75, 0xF7,                   // jnz again
                0xC3,                         // ret
                0xE8, 0x08, 0x00, 0x00, 0x00, // wrapper: call check
                0x74, 0x05,                   // jz done
                0xE8, 0x05, 0x00, 0x00, 0x00, // call bump
                0xC3,                         // done: ret
                0xF6, 0xC1, 0x01,             // check: test cl, 1
                0xC3,                         // ret
                0x40,                         // bump: inc eax
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 16);
            BJIT_CHECK(stop && stop->Registers.EBX == 32);
        });

        const TestCase RedirectedSeries("Changing the first return skips a call and preserves the outer caller", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0x20, 0x00, 0x00, 0x00, // mov ecx, 32
                0xE8, 0x04, 0x00, 0x00, 0x00, // again: call wrapper
                0x49,                         // dec ecx
                0x75, 0xF8,                   // jnz again
                0xC3,                         // ret
                0xE8, 0x09, 0x00, 0x00, 0x00, // wrapper: call redirect
                0x89, 0xC2,                   // mov edx, eax
                0xE8, 0x07, 0x00, 0x00, 0x00, // call skipped
                0x40,                         // target: inc eax
                0xC3,                         // ret
                0x83, 0x04, 0x24, 0x07,       // redirect: add dword [esp], target - return
                0xC3,                         // ret
                0x83, 0xC0, 0x10,             // skipped: add eax, 16
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 32);
            BJIT_CHECK(stop && stop->Registers.ECX == 0);
        });

        const TestCase CallToNext("A call to the next instruction pushes its address", []
        {
            constexpr std::uint8_t Code[] = {
                0xE8, 0x00, 0x00, 0x00, 0x00, // call next
                0x58,                         // next: pop eax
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == SyntheticXBE::TextAddress + 5);
        });
        const TestCase HighByteOnStack("A high byte register loads from and stores to the stack", []
        {
            constexpr std::uint8_t Code[] = {
                0x68, 0x44, 0x33, 0x22, 0x11, // push 0x11223344
                0x31, 0xC9,                   // xor ecx, ecx
                0x8A, 0x6C, 0x24, 0x03,       // mov ch, [esp+3]
                0x88, 0x6C, 0x24, 0x00,       // mov [esp+0], ch
                0x8B, 0x04, 0x24,             // mov eax, [esp]
                0x83, 0xC4, 0x04,             // add esp, 4
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.ECX == 0x1100);
            BJIT_CHECK(stop->Registers.EAX == 0x11223311);
        });
        const TestCase IndirectCalls("Indirect calls reach each target and return into their block", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0x64, 0x00, 0x00, 0x00, // mov ecx, 100
                0xBA, 0x1F, 0x10, 0x01, 0x00, // again: mov edx, one
                0xFF, 0xD2,                   // call edx
                0xBA, 0x23, 0x10, 0x01, 0x00, // mov edx, ten
                0xFF, 0xD2,                   // call edx
                0x49,                         // dec ecx
                0x75, 0xEF,                   // jnz again
                0xC3,                         // ret
                0x90, 0x90, 0x90, 0x90, 0x90, // nop
                0x90,
                0x83, 0xC0, 0x01,             // one: add eax, 1
                0xC3,                         // ret
                0x83, 0xC0, 0x0A,             // ten: add eax, 10
                0xC3,                         // ret
            };
            static_assert(SyntheticXBE::TextAddress == 0x11000);
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 1100);
            BJIT_CHECK(stop->Registers.ECX == 0);
        });

        const TestCase PolymorphicCall("One indirect call reaches each of its targets", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0x64, 0x00, 0x00, 0x00, // mov ecx, 100
                0xBA, 0x1C, 0x10, 0x01, 0x00, // again: mov edx, one
                0xF6, 0xC1, 0x01,             // test cl, 1
                0x74, 0x05,                   // jz go
                0xBA, 0x20, 0x10, 0x01, 0x00, // mov edx, ten
                0xFF, 0xD2,                   // go: call edx
                0x49,                         // dec ecx
                0x75, 0xEC,                   // jnz again
                0xC3,                         // ret
                0x83, 0xC0, 0x01,             // one: add eax, 1
                0xC3,                         // ret
                0x83, 0xC0, 0x0A,             // ten: add eax, 10
                0xC3,                         // ret
            };
            static_assert(SyntheticXBE::TextAddress == 0x11000);
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 550);
        });

        const TestCase PolymorphicJumpKeepingFlags("One indirect jump reaches each of its targets with the flags they read", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0x64, 0x00, 0x00, 0x00, // mov ecx, 100
                0xBA, 0x1D, 0x10, 0x01, 0x00, // again: mov edx, one
                0xF6, 0xC1, 0x01,             // test cl, 1
                0x74, 0x05,                   // jz go
                0xBA, 0x22, 0x10, 0x01, 0x00, // mov edx, ten
                0xF9,                         // go: stc
                0xFF, 0xE2,                   // jmp edx
                0x49,                         // back: dec ecx
                0x75, 0xEB,                   // jnz again
                0xC3,                         // ret
                0x83, 0xD0, 0x00,             // one: adc eax, 0
                0xEB, 0xF7,                   // jmp back
                0x83, 0xD0, 0x09,             // ten: adc eax, 9
                0xEB, 0xF2,                   // jmp back
            };
            static_assert(SyntheticXBE::TextAddress == 0x11000);
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 550);
        });

        const TestCase IndirectCollision("Indirect calls distinguish targets sharing the same low 16 bits", []
        {
            constexpr std::uint8_t Code[] = {
                0x68, 0x80, 0x10, 0x01, 0x00, // push first
                0xFF, 0x14, 0x24,             // call [esp]
                0xFF, 0x14, 0x24,             // call [esp]
                0x68, 0x80, 0x10, 0x02, 0x00, // push second
                0xFF, 0x14, 0x24,             // call [esp]
                0xFF, 0x14, 0x24,             // call [esp]
                0x58,                         // pop eax
                0xFF, 0x14, 0x24,             // call [esp]
                0x58,                         // pop eax
                0xC3,                         // ret
            };
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            unsigned order = 0;
            for (unsigned i : { 1u, 2u })
            {
                machine.BindFunction((i << 16) + 0x1080, [i, &order](guest::CallFrame&)
                {
                    order = order * 10 + i;
                }, guest::CallingConvention::Cdecl, 0);
            }
            const auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(order == 11221);
        });

        const TestCase IndirectTargetRewritten("An indirect call whose target is rewritten runs the new code", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x03, 0x00, 0x00, 0x00, // mov ecx, 3
                0x31, 0xDB,                   // xor ebx, ebx
                0xBA, 0x30, 0x10, 0x01, 0x00, // again: mov edx, Function
                0xFF, 0xD2,                   // call edx
                0x01, 0xC3,                   // add ebx, eax
                0xE8, 0x2B, 0x00, 0x00, 0x00, // call Writer
                0x49,                         // dec ecx
                0x75, 0xEF,                   // jnz again
                0xC3,                         // ret
                0x90, 0x90, 0x90, 0x90, 0x90, // nop, so that no block of the loop's
                0x90, 0x90, 0x90, 0x90, 0x90, // reaches Function, as invalidation sees
                0x90, 0x90, 0x90, 0x90, 0x90, // them
                0x90, 0x90, 0x90, 0x90, 0x90,
                0x90, 0x90, 0x90,
                0xB8, 0x01, 0x00, 0x00, 0x00, // Function: mov eax, 1
                0xC3,                         // ret
            };
            constexpr guest::Address Function = SyntheticXBE::TextAddress + 0x30;
            constexpr guest::Address Writer = SyntheticXBE::TextAddress + 0x40;
            static_assert(sizeof(Code) == Function - SyntheticXBE::TextAddress + 6);
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            // After the second call, once the first put Function in the table.
            machine.BindFunction(Writer, [&machine, calls = std::make_shared<int>(0)](guest::CallFrame&)
            {
                if (++*calls == 2)
                {
                    constexpr std::uint8_t Two[] = { 0x02 };
                    BJIT_CHECK(machine.WriteCode(Function + 1, Two));
                }
            }, guest::CallingConvention::Cdecl, 0);
            const auto stop = machine.Run();
            BJIT_CHECK(stop);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 4);
        });

        const TestCase CodeRewrittenByCall("A call whose Function rewrites the Code after it returns to the new code", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x03, 0x00, 0x00, 0x00, // mov ecx, 3
                0x31, 0xDB,                   // xor ebx, ebx
                0xE8, 0x34, 0x00, 0x00, 0x00, // again: call Function
                0xB8, 0x01, 0x00, 0x00, 0x00, // Value: mov eax, 1
                0x01, 0xC3,                   // add ebx, eax
                0x49,                         // dec ecx
                0x75, 0xF1,                   // jnz again
                0xC3,                         // ret
            };
            constexpr guest::Address Function = SyntheticXBE::TextAddress + 0x40;
            constexpr guest::Address Value = SyntheticXBE::TextAddress + 0x0C;
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            // On the third call, which the second linked, so that it returns into the block
            // that called it.
            machine.BindFunction(Function, [&machine, calls = std::make_shared<int>(0)](guest::CallFrame&)
            {
                if (++*calls == 3)
                {
                    constexpr std::uint8_t Two[] = { 0x02 };
                    BJIT_CHECK(machine.WriteCode(Value + 1, Two));
                }
            }, guest::CallingConvention::Cdecl, 0);
            const auto stop = machine.Run();
            BJIT_CHECK(stop);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 2);
            BJIT_CHECK(stop->Registers.EBX == 4);
        });
    }
}
