#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Recompiler.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <thread>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        // Loads code as the entry point of a synthetic image and runs it; with stopAfter,
        // requests a stop from another thread after that long.
        std::optional<StopInfo> run(std::span<const std::uint8_t> code, std::optional<std::chrono::milliseconds> stopAfter = std::nullopt)
        {
            Recompiler recompiler;
            auto loaded = recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(code)).value());
            BJIT_CHECK(loaded);
            if (!loaded)
            {
                return std::nullopt;
            }
            std::jthread stopper;
            if (stopAfter)
            {
                stopper = std::jthread([&recompiler, delay = *stopAfter]
                {
                    std::this_thread::sleep_for(delay);
                    recompiler.requestStop();
                });
            }
            auto stop = recompiler.run();
            BJIT_CHECK(stop);
            if (!stop)
            {
                return std::nullopt;
            }
            return *stop;
        }

        const TestCase s_LinkedCalls("Linked blocks and indirect branches run a hot loop of calls", []
        {
            constexpr std::uint8_t code[] = {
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
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 300000);
            BJIT_CHECK(stop->Registers.EBX == 300000);
            BJIT_CHECK(stop->Registers.ECX == 0);
        });

        const TestCase s_FlagsAcrossReturn("A return found in the indirect branch table keeps the flags", []
        {
            constexpr std::uint8_t code[] = {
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
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 6);
        });

        const TestCase s_ReturnWritingFlags("A return to a block that writes the flags first finds it in the table", []
        {
            constexpr std::uint8_t code[] = {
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
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 1000);
            BJIT_CHECK(stop->Registers.ESI == 1000);
            BJIT_CHECK(stop->Registers.ECX == 0);
        });

        const TestCase s_StopLinkedLoop("A stop request ends a thread looping in a linked block", []
        {
            constexpr std::uint8_t code[] = {
                0xEB, 0xFE, // jmp $
            };
            const auto stop = run(code, std::chrono::milliseconds(100));
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Terminated);
        });

        const TestCase s_StopIndirectLoop("A stop request ends a thread looping through indirect branches", []
        {
            constexpr std::uint8_t code[] = {
                0xE8, 0x00, 0x00, 0x00, 0x00, // call next
                0x58,                         // next: pop eax
                0x83, 0xC0, 0x04,             // add eax, 4
                0x50,                         // spin: push eax
                0xC3,                         // ret
            };
            const auto stop = run(code, std::chrono::milliseconds(100));
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Terminated);
        });
    }
}
