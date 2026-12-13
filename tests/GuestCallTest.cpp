#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Where the guest function the tests call starts, 0x40 into .text.
        constexpr guest::Address FunctionAddress = SyntheticXBE::TextAddress + 0x40;
        /// The index of the synthetic image's OPTIONAL section, which is not preloaded.
        constexpr std::size_t OptionalSection = 2;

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

        const TestCase BoundTail("A bound tail returns through the stack left by its guest prologue", []
        {
            constexpr std::uint8_t Code[] = {
                0xBB, 0x21, 0x00, 0x00, 0x00,       // mov ebx, 33
                0x6A, 0x07,                         // push 7
                0xE8, 0x03, 0x00, 0x00, 0x00,       // call prologue
                0x01, 0xD8,                         // add eax, ebx
                0xC3,                               // ret
                0x53,                               // prologue: push ebx
                0x31, 0xDB,                         // xor ebx, ebx
                0xE8, 0x01, 0x00, 0x00, 0x00,       // call helper
                0xF4,                               // tail replaced by the binding
                0x43,                               // helper: inc ebx
                0xC3,                               // ret
            };
            constexpr guest::Address Tail = SyntheticXBE::TextAddress + 23;
            guest::Machine machine = LoadCode(Code);
            machine.BindFunction(Tail, [](guest::CallFrame& frame)
            {
                auto& stack = frame.GetRegister(guest::Register::ESP);
                auto& value = frame.GetRegister(guest::Register::EBX);
                BJIT_CHECK(value == 1);
                value = guest::Load<std::uint32_t>(stack);
                stack += sizeof(value);
                BJIT_CHECK(frame.GetReturnAddress() == SyntheticXBE::TextAddress + 12);
                frame.SetResult(frame.GetArgument(0));
            }, guest::CallingConvention::Stdcall, 1);
            const auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 40);
            BJIT_CHECK(stop && stop->Registers.ESP % 0x1000 == 0);
        });

        const TestCase Call("A host function calls guest code and gets its result", []
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            constexpr std::uint8_t Main[] = {
                0xBB, 0x33, 0x00, 0x00, 0x00,       // mov ebx, 0x33
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xC3,                               // ret
            };
            constexpr std::uint8_t Add[] = {
                0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp+4]
                0x03, 0x44, 0x24, 0x08,             // add eax, [esp+8]
                0x31, 0xDB,                         // xor ebx, ebx
                0xC3,                               // ret
            };
            std::copy(std::begin(Main), std::end(Main), code.begin());
            std::copy(std::begin(Add), std::end(Add), code.begin() + 0x40);
            guest::Machine machine = LoadCode(code);
            std::optional<guest::CallStatus> status;
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame& frame)
            {
                const std::array<std::uint32_t, 2> arguments = { 5, 6 };
                const guest::CallResult result = frame.Call(FunctionAddress, arguments);
                status = result.Status;
                frame.SetResult(result.EAX + 1);
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = machine.Run();
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 12);
            // The call keeps the caller's registers.
            BJIT_CHECK(stop && stop->Registers.EBX == 0x33);
            BJIT_CHECK(stop && stop->Registers.ESP % 0x1000 == 0);
        });

#if defined(__x86_64__) || defined(_M_X64)
        const TestCase GuestControl("A binding without the host's control words runs with the guest's, through a guest call", []
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            constexpr std::uint8_t Main[] = {
                0x68, 0x80, 0x9F, 0x00, 0x00,       // push 0x9f80: flush to zero
                0x0F, 0xAE, 0x14, 0x24,             // ldmxcsr [esp]
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0x0F, 0xAE, 0x1C, 0x24,             // stmxcsr [esp]
                0x5B,                               // pop ebx
                0xFF, 0x15, 0x14, 0x11, 0x01, 0x00, // call [thunk of ordinal 0x31]
                0xC3,                               // ret
            };
            std::copy(std::begin(Main), std::end(Main), code.begin());
            code[0x40] = 0xC3;                      // ret
            guest::Machine machine = LoadCode(code);
            const std::uint32_t host = _mm_getcsr();
            std::optional<std::uint32_t> inGuestControl;
            std::optional<std::uint32_t> inHostControl;
            std::optional<guest::CallStatus> status;
            constexpr guest::BindingTraits None{ .KeepXMM = false, .UseHostControl = false, .KeepFlags = false };
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame& frame)
            {
                inGuestControl = _mm_getcsr();
                status = frame.Call(FunctionAddress, {}).Status;
            }, guest::CallingConvention::Stdcall, 0, None));
            BJIT_CHECK(machine.BindKernelExport(0x31, [&](guest::CallFrame&)
            {
                inHostControl = _mm_getcsr();
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(inGuestControl == 0x9F80u);
            // The guest's after the guest call, and the host's for the next binding that asks.
            BJIT_CHECK(stop && stop->Registers.EBX == 0x9F80u);
            BJIT_CHECK(host != 0x9F80u && inHostControl == host);
        });
#endif

        const TestCase Escape("Guest code that unwinds past a host function continues where it went", []
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            constexpr std::uint8_t Main[] = {
                0x89, 0xE5,                         // mov ebp, esp
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xF4,                               // hlt, never reached
                0xB8, 0x4D, 0x00, 0x00, 0x00,       // landing: mov eax, 77
                0xC3,                               // ret
            };
            constexpr std::uint8_t Unwind[] = {
                0x89, 0xEC,                         // mov esp, ebp
                0xE9, 0xC2, 0xFF, 0xFF, 0xFF,       // jmp landing
            };
            std::copy(std::begin(Main), std::end(Main), code.begin());
            std::copy(std::begin(Unwind), std::end(Unwind), code.begin() + 0x40);
            guest::Machine machine = LoadCode(code);
            std::optional<guest::CallStatus> status;
            bool endedAfterEscape = false;
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame& frame)
            {
                status = frame.Call(FunctionAddress, {}).Status;
                endedAfterEscape = frame.HasEnded();
                frame.SetResult(1);
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = machine.Run();
            BJIT_CHECK(status == guest::CallStatus::Escaped);
            BJIT_CHECK(endedAfterEscape);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop && stop->Registers.EAX == 77);
        });

        const TestCase StopInCall("A stop in called guest code ends the thread", []
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            constexpr std::uint8_t Main[] = {
                0xFF, 0x15, 0x10, 0x11, 0x01, 0x00, // call [thunk of ordinal 1]
                0xC3,                               // ret
            };
            std::copy(std::begin(Main), std::end(Main), code.begin());
            code[0x40] = 0xF4;                      // hlt
            guest::Machine machine = LoadCode(code);
            std::optional<guest::CallStatus> status;
            BJIT_CHECK(machine.BindKernelExport(1, [&](guest::CallFrame& frame)
            {
                status = frame.Call(FunctionAddress, {}).Status;
            }, guest::CallingConvention::Stdcall, 0));
            const auto stop = machine.Run();
            BJIT_CHECK(status == guest::CallStatus::Stopped);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::UnsupportedInstruction);
            BJIT_CHECK(stop && stop->Registers.EIP == FunctionAddress);
        });

        const TestCase Sections("Sections load and unload, and unloaded code is not run", []
        {
            constexpr std::uint8_t Code[] = {
                0x89, 0xE5,                         // mov ebp, esp
                0xE8, 0xF9, 0x2F, 0x00, 0x00,       // call the optional section: ret 0xC2C2
                0x89, 0xEC,                         // mov esp, ebp
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Code);
            BJIT_CHECK(!machine.IsSectionLoaded(OptionalSection));
            BJIT_CHECK(machine.LoadSection(OptionalSection));
            BJIT_CHECK(machine.IsSectionLoaded(OptionalSection));
            BJIT_CHECK(guest::Load<std::uint8_t>(SyntheticXBE::OptionalAddress) == 0xC2);
            const auto loaded = machine.Run();
            BJIT_CHECK(loaded && loaded->Reason == guest::StopReason::ThreadExit);

            BJIT_CHECK(machine.UnloadSection(OptionalSection));
            BJIT_CHECK(!machine.IsSectionLoaded(OptionalSection));
            const auto unloaded = machine.Run();
            BJIT_CHECK(unloaded && unloaded->Reason == guest::StopReason::InvalidTarget && unloaded->Registers.EIP == SyntheticXBE::OptionalAddress);

            BJIT_CHECK(machine.LoadSection(OptionalSection));
            const auto reloaded = machine.Run();
            BJIT_CHECK(reloaded && reloaded->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(machine.LoadSection(9).error().Code == ErrorCode::InvalidArgument);
        });
    }
}

// clang-format on
