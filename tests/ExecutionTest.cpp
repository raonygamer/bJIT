#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Recompiler.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        // Loads code as the entry point of a synthetic image and runs it.
        std::optional<StopInfo> run(std::span<const std::uint8_t> code)
        {
            Recompiler recompiler;
            auto loaded = recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(code)).value());
            BJIT_CHECK(loaded);
            if (!loaded)
            {
                return std::nullopt;
            }
            auto stop = tests::run(recompiler);
            BJIT_CHECK(stop);
            if (!stop)
            {
                return std::nullopt;
            }
            return *stop;
        }

        const TestCase s_CallAndReturn("Translated code calls, returns and keeps the stack", []
        {
            constexpr std::uint8_t code[] = {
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
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 12);
            BJIT_CHECK(stop->Registers.EBX == 12);
            BJIT_CHECK(stop->Registers.ECX == 7);
            // Balanced: only the start routine's return address was popped from the stack top.
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase s_Loop("LOOP and conditional branches follow i386 semantics", []
        {
            constexpr std::uint8_t code[] = {
                0x31, 0xC0,                   // xor eax, eax
                0xB9, 0x0A, 0x00, 0x00, 0x00, // mov ecx, 10
                0x01, 0xC8,                   // add eax, ecx
                0xE2, 0xFC,                   // loop -4
                0x83, 0xF8, 0x37,             // cmp eax, 55
                0x75, 0x02,                   // jne +2
                0xB3, 0x01,                   // mov bl, 1
                0xC3,                         // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX == 55);
            BJIT_CHECK(stop->Registers.ECX == 0);
            BJIT_CHECK((stop->Registers.EBX & 0xFF) == 1);
        });

        const TestCase s_Wraparound("Address arithmetic wraps at 4 GB", []
        {
            constexpr std::uint8_t code[] = {
                0xBB, 0x08, 0x11, 0x01, 0x00, // mov ebx, 0x11108
                0xB9, 0xFC, 0xFF, 0xFF, 0xFF, // mov ecx, -4
                0x8B, 0x04, 0x0B,             // mov eax, [ebx+ecx] (0x11104)
                0xC3,                         // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            // .data is filled with 0xC1 bytes.
            BJIT_CHECK(stop->Registers.EAX == 0xC1C1C1C1);
        });

        const TestCase s_ImplicitAndStack("String instructions, XLAT, high bytes and ESP writes address guest memory", []
        {
            constexpr std::uint8_t code[] = {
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
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EDI == 0x11208);
            BJIT_CHECK(stop->Registers.EAX == 0x44332233);
            BJIT_CHECK(stop->Registers.ESI == 0x44332233);
            BJIT_CHECK(stop->Registers.EDX == 0x44332211);
            BJIT_CHECK(stop->Registers.ECX == 0xFFFF22FC);
            BJIT_CHECK(stop->Registers.EBX == 0x13300);
            BJIT_CHECK(stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase s_Stack("PUSH, POP, PUSHFD, POPFD, PUSHAD and POPAD keep i386 semantics", []
        {
            constexpr std::uint8_t code[] = {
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
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK((stop->Registers.EDX & 0xFF) == 1);
            BJIT_CHECK(stop->Registers.EDI == 0xFFFFFFFC);
            BJIT_CHECK(stop->Registers.ESI == 0x1234);
        });

        const TestCase s_FS("FS addresses the thread's KPCR", []
        {
            constexpr std::uint8_t code[] = {
                0x64, 0xA1, 0x1C, 0x00, 0x00, 0x00,       // mov eax, fs:[0x1C] (SelfPcr)
                0x64, 0x8B, 0x0D, 0x28, 0x00, 0x00, 0x00, // mov ecx, fs:[0x28] (CurrentThread)
                0x64, 0x8B, 0x15, 0x04, 0x00, 0x00, 0x00, // mov edx, fs:[0x04] (StackBase)
                0x64, 0x89, 0x0D, 0x00, 0x00, 0x00, 0x00, // mov fs:[0], ecx (ExceptionList)
                0x64, 0x8B, 0x35, 0x00, 0x00, 0x00, 0x00, // mov esi, fs:[0]
                0xC3,                                     // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EAX != 0 && stop->Registers.EAX < 0x80000000);
            BJIT_CHECK(stop->Registers.ECX == stop->Registers.EAX + 0x1000);
            BJIT_CHECK(stop->Registers.EDX == stop->Registers.ESP);
            BJIT_CHECK(stop->Registers.ESI == stop->Registers.ECX);
        });

        const TestCase s_KernelCall("Calls through the kernel thunk table stop with the ordinal", []
        {
            constexpr std::uint8_t code[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [0x11110] (kernel import 1)
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::KernelCall);
            BJIT_CHECK(stop->KernelOrdinal == 1);
        });

        const TestCase s_Fault("An access violation stops at the faulting instruction", []
        {
            constexpr std::uint8_t code[] = {
                0xBB, 0x01, 0x00, 0x00, 0x00, // mov ebx, 1
                0xA1, 0x04, 0x00, 0x00, 0x80, // mov eax, [0x80000004]
                0xC3,                         // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Fault);
            BJIT_CHECK(stop->Fault == FaultKind::AccessViolation);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 5);
            BJIT_CHECK(stop->Registers.EBX == 1);
            BJIT_CHECK(stop->Instruction.starts_with("mov eax"));
            BJIT_CHECK(stop->FaultAddress == 0x80000004);
        });

        const TestCase s_ChecksComputedExits("Coherence checks a block's first runs where the block leaves for a computed address too", []
        {
            // A function called often enough that its block and those around its call run
            // unchecked, linked and in the table of indirect entries; then blocks that
            // run for the first time, and call it through a register.
            std::uint8_t code[] = {
                0x31, 0xD2,                   // xor edx, edx
                0xB9, 0x28, 0x00, 0x00, 0x00, // mov ecx, 40
                0xE8, 0x13, 0x00, 0x00, 0x00, // often: call count
                0x49,                         // dec ecx
                0x75, 0xF8,                   // jnz often
                0xBB, 0x03, 0x00, 0x00, 0x00, // mov ebx, 3
                0xB8, 0x00, 0x00, 0x00, 0x00, // late: mov eax, count
                0xFF, 0xD0,                   // call eax
                0x4B,                         // dec ebx
                0x75, 0xF6,                   // jnz late
                0xC3,                         // ret
                0x42,                         // count: inc edx
                0xC3,                         // ret
            };
            constexpr std::size_t CountOffset = 0x1F;
            constexpr std::size_t CountOperand = 0x15;
            const Address count = SyntheticXBE::TextAddress + CountOffset;
            std::memcpy(code + CountOperand, &count, sizeof(count));
            const std::uint64_t before = coherenceChecks();
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EDX == 43);
            // Each block's runs up to the sixteenth: the entry's 1, the 3 blocks of the
            // first loop's 16 each, then every run of the blocks after it, 1 for the one
            // the second loop is entered by, 2 and 3 for its two, and the return's 1. The
            // late calls reach a block the table has, and are checked as the others are.
            if (executionMode() == ExecutionMode::Lowered && coherenceReference() == CoherenceReference::Interpreted)
            {
                BJIT_CHECK(coherenceChecks() - before == 1 + 3 * 16 + 1 + 2 + 3 + 1);
            }
        });

        const TestCase s_StoreFault("A store that faults stops at its instruction", []
        {
            constexpr std::uint8_t code[] = {
                0xBB, 0x01, 0x00, 0x00, 0x00, // mov ebx, 1
                0xA3, 0x04, 0x00, 0x00, 0x80, // mov [0x80000004], eax
                0xC3,                         // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Fault);
            BJIT_CHECK(stop->Fault == FaultKind::AccessViolation);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 5);
            BJIT_CHECK(stop->Registers.EBX == 1);
            BJIT_CHECK(stop->Instruction.starts_with("mov"));
            BJIT_CHECK(stop->FaultAddress == 0x80000004);
        });

        const TestCase s_UpdateFault("An instruction on memory that faults stops at it, its flags unread", []
        {
            constexpr std::uint8_t code[] = {
                0xBB, 0x01, 0x00, 0x00, 0x00,       // mov ebx, 1
                0xFF, 0x0D, 0x04, 0x00, 0x00, 0x80, // dec dword [0x80000004]
                0x31, 0xC0,                         // xor eax, eax
                0xC3,                               // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Fault);
            BJIT_CHECK(stop->Fault == FaultKind::AccessViolation);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 5);
            BJIT_CHECK(stop->Registers.EBX == 1);
            BJIT_CHECK(stop->Instruction.starts_with("dec"));
            BJIT_CHECK(stop->FaultAddress == 0x80000004);
        });

        // A fault stops its thread with the state as found (semantics.md): the registers
        // the fill would change and the flags are not checked, and one element faults
        // where any run of it would. The thread comes back to the host with the
        // direction flag the host's code needs clear.
        const TestCase s_StringFault("A downward fill that faults stops at its instruction", []
        {
            constexpr std::uint8_t code[] = {
                0xBB, 0x01, 0x00, 0x00, 0x00, // mov ebx, 1
                0xBF, 0x10, 0x00, 0x00, 0x80, // mov edi, 0x80000010
                0xB9, 0x01, 0x00, 0x00, 0x00, // mov ecx, 1
                0xFD,                         // std
                0xF3, 0xAB,                   // rep stosd
                0xC3,                         // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Fault);
            BJIT_CHECK(stop->Fault == FaultKind::AccessViolation);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 16);
            BJIT_CHECK(stop->Registers.EBX == 1);
            BJIT_CHECK(stop->Instruction.starts_with("rep stos"));
            BJIT_CHECK(stop->FaultAddress == 0x80000010);
            const auto after = run(code);
            BJIT_CHECK(after && after->Reason == StopReason::Fault && after->Registers.EIP == stop->Registers.EIP);
        });

        const TestCase s_CheckedFault("A load that faults in a block whose entry checks the x87's state stops at it", []
        {
            // FNSTSW reads the x87's stack top, which a lowered block assumes and checks
            // as it is entered, ahead of its code.
            constexpr std::uint8_t code[] = {
                0xDF, 0xE0,                         // fnstsw ax
                0x8B, 0x0D, 0x04, 0x00, 0x00, 0x80, // mov ecx, [0x80000004]
                0xC3,                               // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Fault);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 2);
            BJIT_CHECK(stop->FaultAddress == 0x80000004);
        });

        // After a handler's call, which leaves guest state in the context, two loads'
        // landings move what each found in the homes: the second's are the first's and
        // ESI, so lowered, it stores ESI and goes on into the first's.
        const TestCase s_ChainedFault("A load that faults where its landing goes on into another's stops at it with every register", []
        {
            constexpr std::uint8_t code[] = {
                0xD9, 0x04, 0x24,                   // fld dword [esp]
                0xD9, 0xFE,                         // fsin
                0xBA, 0x05, 0x00, 0x00, 0x00,       // mov edx, 5
                0x8B, 0x04, 0x24,                   // mov eax, [esp]
                0xBE, 0x07, 0x00, 0x00, 0x00,       // mov esi, 7
                0x8B, 0x0D, 0x04, 0x00, 0x00, 0x80, // mov ecx, [0x80000004]
                0xC3,                               // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::Fault);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 18);
            BJIT_CHECK(stop->Registers.EDX == 5);
            BJIT_CHECK(stop->Registers.ESI == 7);
            BJIT_CHECK(stop->FaultAddress == 0x80000004);
        });

        const TestCase s_Unsupported("Unsupported instructions stop before they run", []
        {
            constexpr std::uint8_t code[] = {
                0x43, // inc ebx
                0xF4, // hlt
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::UnsupportedInstruction);
            BJIT_CHECK(stop->Registers.EIP == SyntheticXBE::TextAddress + 1);
            BJIT_CHECK(stop->Registers.EBX == 1);
        });

        const TestCase s_TimeStampCounter("RDTSC counts forward at the Xbox CPU's rate", []
        {
            constexpr std::uint8_t code[] = {
                0x0F, 0x31, // rdtsc
                0x89, 0xC3, // mov ebx, eax
                0x89, 0xD6, // mov esi, edx
                0x0F, 0x31, // rdtsc
                0xC3,       // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            const std::uint64_t first = std::uint64_t(stop->Registers.ESI) << 32 | stop->Registers.EBX;
            const std::uint64_t second = std::uint64_t(stop->Registers.EDX) << 32 | stop->Registers.EAX;
            BJIT_CHECK(second >= first);
            // The two reads are microseconds apart, not seconds.
            BJIT_CHECK(second - first < TimeStampFrequency);
        });

        const TestCase s_CacheWriteBack("Writing back the caches does nothing", []
        {
            constexpr std::uint8_t code[] = {
                0x43,       // inc ebx
                0x0F, 0x09, // wbinvd
                0x43,       // inc ebx
                0xC3,       // ret
            };
            const auto stop = run(code);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 2);
        });
    }
}

// clang-format on
