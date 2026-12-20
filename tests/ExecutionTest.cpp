#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

#include <cstdint>
#include <optional>
#include <span>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Loads code as the entry point of a synthetic image and runs it.
        ///
        /// @param code The machine code.
        /// @return Where the run stopped, or nothing where the image did not load or the run
        ///         failed, which is recorded as a failed check.
        std::optional<guest::StopInfo> Run(std::span<const std::uint8_t> code)
        {
            guest::Machine machine;
            auto loaded = machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(code)).value());
            BJIT_CHECK(loaded);
            if (!loaded)
            {
                return std::nullopt;
            }
            auto stop = machine.Run();
            BJIT_CHECK(stop);
            if (!stop)
            {
                return std::nullopt;
            }
            return *stop;
        }

        const TestCase CallAndReturn("Translated code calls, returns and keeps the stack", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0x05, 0x00, 0x00, 0x00, // mov eax, 5
                0xB9, 0x07, 0x00, 0x00, 0x00, // mov ecx, 7
                0x51,                         // push ecx
                0xE8, 0x04, 0x00, 0x00, 0x00, // call add
                0x59,                         // pop ecx
                0x89, 0xC3,                   // mov ebx, eax
                0xC3,                         // ret
                0x03, 0x44, 0x24, 0x04,       // add: add eax, [esp+4]
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 12);
            BJIT_CHECK(stop->Registers.EBX == 12);
            BJIT_CHECK(stop->Registers.ECX == 7);
            // Balanced: only the start routine's return address was popped from the stack top.
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase PushStackPointer("PUSH ESP saves the old pointer and a merged POP and PUSH reuse the slot", []
        {
            constexpr std::uint8_t Code[] = {
                0x89, 0xE2,       // mov edx, esp
                0x54,             // push esp
                0x8B, 0x0C, 0x24, // mov ecx, [esp]
                0x58,             // pop eax
                0x6A, 0x07,       // push 7
                0x8B, 0x1C, 0x24, // mov ebx, [esp]
                0x5E,             // pop esi
                0xC3,             // ret
            };
            const auto stop = Run(Code);
            if (!stop)
                return;
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.ECX == stop->Registers.EDX);
            BJIT_CHECK(stop->Registers.EAX == stop->Registers.EDX);
            BJIT_CHECK(stop->Registers.EBX == 7);
            BJIT_CHECK(stop->Registers.ESI == 7);
            BJIT_CHECK(stop->Registers.ESP == stop->Registers.EDX + 4);
        });

        const TestCase RestoreAndReturn("POP before RET restores the saved value and discards the argument", []
        {
            constexpr std::uint8_t Code[] = {
                0x89, 0xE2,                   // mov edx, esp
                0x6A, 0x09,                   // push 9
                0xE8, 0x03, 0x00, 0x00, 0x00, // call callee
                0x29, 0xE2,                   // sub edx, esp
                0xC3,                         // ret
                0x6A, 0x07,                   // callee: push 7
                0x8B, 0x44, 0x24, 0x08,       // mov eax, [esp+8]
                0x59,                         // pop ecx
                0xC2, 0x04, 0x00,             // ret 4
            };
            const auto stop = Run(Code);
            if (!stop)
                return;
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 9);
            BJIT_CHECK(stop->Registers.ECX == 7);
            BJIT_CHECK(stop->Registers.EDX == 0);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase Loop("LOOP and conditional branches follow i386 semantics", []
        {
            constexpr std::uint8_t Code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0x0A, 0x00, 0x00, 0x00, // mov ecx, 10
                0x01, 0xC8,                   // add eax, ecx
                0xE2, 0xFC,                   // loop -4
                0x83, 0xF8, 0x37,             // cmp eax, 55
                0x75, 0x02,                   // jne +2
                0xB3, 0x01,                   // mov bl, 1
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 55);
            BJIT_CHECK(stop->Registers.ECX == 0);
            BJIT_CHECK((stop->Registers.EBX & 0xFF) == 1);
        });

        const TestCase Wraparound("Address arithmetic wraps at 4 GB", []
        {
            constexpr std::uint8_t Code[] = {
                0xBB, 0x08, 0x11, 0x01, 0x00, // mov ebx, 0x11108
                0xB9, 0xFC, 0xFF, 0xFF, 0xFF, // mov ecx, -4
                0x8B, 0x04, 0x0B,             // mov eax, [ebx+ecx] (0x11104)
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            // .data is filled with 0xC1 bytes.
            BJIT_CHECK(stop->Registers.EAX == 0xC1C1C1C1);
        });

        const TestCase ImplicitAndStack("String instructions, XLAT, high bytes and ESP writes address guest memory", []
        {
            constexpr std::uint8_t Code[] = {
                0xBF, 0x00, 0x12, 0x01, 0x00,       // mov edi, 0x11200
                0xB8, 0x11, 0x22, 0x33, 0x44,       // mov eax, 0x44332211
                0xB9, 0x02, 0x00, 0x00, 0x00,       // mov ecx, 2
                0xF3, 0xAB,                         // rep stosd
                0xBB, 0x00, 0x12, 0x01, 0x00,       // mov ebx, 0x11200
                0xB0, 0x06,                         // mov al, 6
                0xD7,                               // xlatb (0x33)
                0x55,                               // push ebp
                0x89, 0xE5,                         // mov ebp, esp
                0x81, 0xEC, 0x00, 0x01, 0x00, 0x00, // sub esp, 0x100
                0x83, 0xE4, 0xF0,                   // and esp, -16
                0x89, 0x04, 0x24,                   // mov [esp], eax
                0x8B, 0x34, 0x24,                   // mov esi, [esp]
                0xB9, 0xFC, 0xFF, 0xFF, 0xFF,       // mov ecx, -4
                0x8B, 0x91, 0x04, 0x12, 0x01, 0x00, // mov edx, [ecx+0x11204] (0x11200)
                0x8A, 0x3D, 0x02, 0x12, 0x01, 0x00, // mov bh, [0x11202] (0x33)
                0x8A, 0xA9, 0x05, 0x12, 0x01, 0x00, // mov ch, [ecx+0x11205] (0x22 at 0x11201)
                0xC9,                               // leave
                0xC3,                               // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EDI == 0x11208);
            BJIT_CHECK(stop->Registers.EAX == 0x44332233);
            BJIT_CHECK(stop->Registers.ESI == 0x44332233);
            BJIT_CHECK(stop->Registers.EDX == 0x44332211);
            BJIT_CHECK(stop->Registers.ECX == 0xFFFF22FC);
            BJIT_CHECK(stop->Registers.EBX == 0x13300);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase Stack("PUSH, POP, PUSHFD, POPFD, PUSHAD and POPAD keep i386 semantics", []
        {
            constexpr std::uint8_t Code[] = {
                0xF9,                         // stc
                0x9C,                         // pushfd
                0xF8,                         // clc
                0x9D,                         // popfd
                0x0F, 0x92, 0xC2,             // setc dl
                0x6A, 0xFC,                   // push -4
                0x5F,                         // pop edi
                0xFF, 0x34, 0x24,             // push [esp] (the return address)
                0x8F, 0x44, 0x24, 0xFC,       // pop [esp-4] (addressed after the pop)
                0xBE, 0x34, 0x12, 0x00, 0x00, // mov esi, 0x1234
                0x60,                         // pushad
                0x31, 0xF6,                   // xor esi, esi
                0x61,                         // popad
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK((stop->Registers.EDX & 0xFF) == 1);
            BJIT_CHECK(stop->Registers.EDI == 0xFFFFFFFC);
            BJIT_CHECK(stop->Registers.ESI == 0x1234);
        });

        const TestCase FS("FS addresses the thread's KPCR", []
        {
            constexpr std::uint8_t Code[] = {
                0x64, 0xA1, 0x1C, 0x00, 0x00, 0x00,       // mov eax, fs:[0x1C] (SelfPcr)
                0x64, 0x8B, 0x0D, 0x28, 0x00, 0x00, 0x00, // mov ecx, fs:[0x28] (CurrentThread)
                0x64, 0x8B, 0x15, 0x04, 0x00, 0x00, 0x00, // mov edx, fs:[0x04] (StackBase)
                0x64, 0x89, 0x0D, 0x00, 0x00, 0x00, 0x00, // mov fs:[0], ecx (ExceptionList)
                0x64, 0x8B, 0x35, 0x00, 0x00, 0x00, 0x00, // mov esi, fs:[0]
                0xC3,                                     // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX != 0 && stop->Registers.EAX < 0x80000000);
            BJIT_CHECK(stop->Registers.ECX == stop->Registers.EAX + 0x1000);
            BJIT_CHECK(stop->Registers.EDX == stop->Registers.ESP);
            BJIT_CHECK(stop->Registers.ESI == stop->Registers.ECX);
        });

        const TestCase KernelCall("Calls through the kernel thunk table stop with the ordinal", []
        {
            constexpr std::uint8_t Code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [0x11110] (kernel import 1)
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::KernelCall);
            BJIT_CHECK(stop->KernelOrdinal == 1);
        });

        const TestCase Fault("An access violation stops at the faulting instruction", []
        {
            constexpr std::uint8_t Code[] = {
                0xBB, 0x01, 0x00, 0x00, 0x00, // mov ebx, 1
                0xA1, 0x04, 0x00, 0x00, 0x80, // mov eax, [0x80000004]
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::Fault);
            BJIT_CHECK(stop->Fault == guest::FaultKind::AccessViolation);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 5);
            BJIT_CHECK(stop->Registers.EBX == 1);
            BJIT_CHECK(stop->Instruction.starts_with("mov eax"));
            BJIT_CHECK(stop->FaultAddress == 0x80000004);
        });

        const TestCase WrappedField("A field wrapping into the null page faults at its guest address", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0xF8, 0xFF, 0xFF, 0xFF, // mov eax, -8
                0x8B, 0x40, 0x0C,             // mov eax, [eax+12]
                0xC3,                         // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::Fault);
            BJIT_CHECK(stop->Fault == guest::FaultKind::AccessViolation);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 5);
            BJIT_CHECK(stop->Registers.EAX == 0xfffffff8);
            BJIT_CHECK(stop->FaultAddress == 4);
        });

        const TestCase Unsupported("Unsupported instructions stop before they run", []
        {
            constexpr std::uint8_t Code[] = {
                0x43, // inc ebx
                0xF4, // hlt
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::UnsupportedInstruction);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 1);
            BJIT_CHECK(stop->Registers.EBX == 1);
        });

        const TestCase TimeStampCounter("RDTSC counts forward at the Xbox CPU's rate", []
        {
            constexpr std::uint8_t Code[] = {
                0x0F, 0x31, // rdtsc
                0x89, 0xC3, // mov ebx, eax
                0x89, 0xD6, // mov esi, edx
                0x0F, 0x31, // rdtsc
                0xC3,       // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            const std::uint64_t first = std::uint64_t(stop->Registers.ESI) << 32 | stop->Registers.EBX;
            const std::uint64_t second = std::uint64_t(stop->Registers.EDX) << 32 | stop->Registers.EAX;
            BJIT_CHECK(second >= first);
            // The two reads are microseconds apart, not seconds.
            BJIT_CHECK(second - first < guest::TimeStampFrequency);
        });

        const TestCase CacheWriteBack("Writing back the caches does nothing", []
        {
            constexpr std::uint8_t Code[] = {
                0x43,       // inc ebx
                0x0F, 0x09, // wbinvd
                0x43,       // inc ebx
                0xC3,       // ret
            };
            const auto stop = Run(Code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 2);
        });
    }
}

// clang-format on
