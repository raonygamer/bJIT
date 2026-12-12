#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/FloatingState.hpp>
#include <bjit/guest/Machine.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        constexpr guest::Address s_FunctionAddress = SyntheticXBE::TextAddress + 0x40;

        // cdecl: the sum of its two arguments; clears EBX.
        constexpr std::uint8_t s_Add[] = {
            0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp+4]
            0x03, 0x44, 0x24, 0x08,             // add eax, [esp+8]
            0x31, 0xDB,                         // xor ebx, ebx
            0xC3,                               // ret
        };

        // Calls the add function with 5 and 6, directly.
        constexpr std::uint8_t s_CallAdd[] = {
            0x6A, 0x06,                         // push 6
            0x6A, 0x05,                         // push 5
            0xE8, 0x37, 0x00, 0x00, 0x00,       // call add
            0x83, 0xC4, 0x08,                   // add esp, 8
            0xC3,                               // ret
        };

        guest::Machine loadCode(std::span<const std::uint8_t> main, std::span<const std::uint8_t> function = {})
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            std::ranges::copy(main, code.begin());
            std::ranges::copy(function, code.begin() + 0x40);
            guest::Machine recompiler;
            BJIT_CHECK(recompiler.LoadXBE(xbe::File::Parse(SyntheticXBE::build(code)).value()));
            return recompiler;
        }

        std::optional<guest::StopInfo> run(guest::Machine& recompiler)
        {
            auto stop = recompiler.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        std::uint32_t eaxOf(const std::optional<guest::StopInfo>& stop)
        {
            return stop ? stop->Registers.EAX : 0xDEADBEEF;
        }

        constexpr std::uint8_t s_AddTwo[] = {
            0xB8, 0x01, 0x00, 0x00, 0x00,       // mov eax, 1
            0x83, 0xC0, 0x02,                   // add eax, 2 (hooked)
            0x89, 0xC3,                         // mov ebx, eax
            0xC3,                               // ret
        };
        constexpr guest::Address s_Hooked = SyntheticXBE::TextAddress + 5;

        const TestCase s_Registers("An instruction hook sees and changes the guest's registers before the instruction", []
        {
            guest::Machine recompiler = loadCode(s_AddTwo);
            std::optional<std::uint32_t> seen;
            std::optional<guest::Address> next;
            recompiler.GetHookManager().HookInstruction(s_Hooked, [&](hook::InstructionContext& context)
            {
                seen = context.GetRegister(guest::Register::EAX);
                next = context.GetNextAddress();
                context.GetRegister(guest::Register::EAX) = 10;
            });
            const auto stop = run(recompiler);
            BJIT_CHECK(seen == 1u);
            BJIT_CHECK(next == s_Hooked + 3);
            BJIT_CHECK(eaxOf(stop) == 12);
            BJIT_CHECK(stop && stop->Registers.EBX == 12);
        });

        const TestCase s_Order("Hooks on one instruction run in the order they were added", []
        {
            guest::Machine recompiler = loadCode(s_AddTwo);
            hook::Manager& hooks = recompiler.GetHookManager();
            const hook::ID first = hooks.HookInstruction(s_Hooked, [](hook::InstructionContext& context)
            {
                context.GetRegister(guest::Register::EAX) = 3;
            });
            const hook::ID second = hooks.HookInstruction(s_Hooked, [](hook::InstructionContext& context)
            {
                context.GetRegister(guest::Register::EAX) *= 5;
            });
            BJIT_CHECK((hooks.GetInstructionHooksAt(s_Hooked) == std::vector{ first, second }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 17);
        });

        const TestCase s_Skip("An instruction hook skips the instruction or goes elsewhere", []
        {
            constexpr std::uint8_t main[] = {
                0xB8, 0x01, 0x00, 0x00, 0x00,       // mov eax, 1
                0x83, 0xC0, 0x02,                   // add eax, 2 (hooked)
                0x83, 0xC0, 0x04,                   // add eax, 4
                0xC3,                               // ret
            };
            constexpr std::uint8_t elsewhere[] = {
                0xB8, 0x63, 0x00, 0x00, 0x00,       // mov eax, 99
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(main, elsewhere);
            const hook::ID skip = recompiler.GetHookManager().HookInstruction(s_Hooked, [](hook::InstructionContext& context)
            {
                context.Skip();
            });
            BJIT_CHECK(eaxOf(run(recompiler)) == 5);

            BJIT_CHECK(recompiler.GetHookManager().Unhook(skip));
            recompiler.GetHookManager().HookInstruction(s_Hooked, [](hook::InstructionContext& context)
            {
                context.ContinueAt(s_FunctionAddress);
            });
            BJIT_CHECK(eaxOf(run(recompiler)) == 99);
        });

        const TestCase s_Unhook("An instruction left without hooks runs as before", []
        {
            guest::Machine recompiler = loadCode(s_AddTwo);
            const hook::ID id = recompiler.GetHookManager().HookInstruction(s_Hooked, [](hook::InstructionContext& context)
            {
                context.GetRegister(guest::Register::EAX) = 10;
            });
            BJIT_CHECK(eaxOf(run(recompiler)) == 12);
            BJIT_CHECK(recompiler.GetHookManager().Unhook(id));
            BJIT_CHECK(recompiler.GetHookManager().GetInstructionHooksAt(s_Hooked).empty());
            BJIT_CHECK(eaxOf(run(recompiler)) == 3);
            BJIT_CHECK(recompiler.GetHookManager().Unhook(id).error().Code == ErrorCode::NotFound);
        });

        const TestCase s_CallFromInstruction("An instruction hook calls guest code and the thread goes on as it was", []
        {
            constexpr std::uint8_t main[] = {
                0xBB, 0x33, 0x00, 0x00, 0x00,       // mov ebx, 0x33
                0xB8, 0x00, 0x00, 0x00, 0x00,       // mov eax, 0
                0x83, 0xC0, 0x01,                   // add eax, 1 (hooked)
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(main, s_Add);
            std::optional<guest::CallStatus> status;
            recompiler.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 10, [&](hook::InstructionContext& context)
            {
                const std::array<std::uint32_t, 2> arguments = { 5, 6 };
                const guest::CallResult result = context.Call(s_FunctionAddress, arguments);
                status = result.Status;
                context.GetRegister(guest::Register::EAX) = result.EAX;
            });
            const auto stop = run(recompiler);
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(eaxOf(stop) == 12);
            BJIT_CHECK(stop && stop->Registers.EBX == 0x33);
        });

#if defined(__x86_64__) || defined(_M_X64)
        // x87 is translated on x86-64 hosts only. Host code leaves the guest's x87 registers
        // as it finds them, and may use those free.
        const TestCase s_FloatingState("The x87 stack the hooked instruction sees survives hooks that use its free registers", []
        {
            constexpr std::uint8_t main[] = {
                0xD9, 0xE8,                         // fld1
                0xD9, 0xE8,                         // fld1 (hooked)
                0xDE, 0xC1,                         // faddp st(1), st
                0x50,                               // push eax
                0xDB, 0x1C, 0x24,                   // fistp dword [esp]
                0x58,                               // pop eax
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(main);
            volatile long double product = 0;
            recompiler.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 2, [&](hook::InstructionContext&)
            {
                volatile long double values[8] = { 1.5L, 2.5L, 3.5L, 4.5L, 5.5L, 6.5L, 7.5L, 8.5L };
                long double result = 1;
                for (const volatile long double& value : values)
                {
                    result *= value;
                }
                product = result;
            });
            BJIT_CHECK(eaxOf(run(recompiler)) == 2);
            BJIT_CHECK(product > 1);
        });

        const TestCase s_FloatingStateKept("A hook keeps MMX's state aside to use the x87, and puts it back", []
        {
            constexpr std::uint8_t main[] = {
                0xB8, 0x78, 0x56, 0x34, 0x12, // mov eax, 0x12345678
                0x0F, 0x6E, 0xC0,             // movd mm0, eax
                0x31, 0xC0,                   // xor eax, eax
                0x90,                         // nop (hooked)
                0x0F, 0x7E, 0xC0,             // movd eax, mm0
                0x0F, 0x77,                   // emms
                0xC3,                         // ret
            };
            guest::Machine recompiler = loadCode(main);
            volatile long double product = 0;
            recompiler.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 10, [&](hook::InstructionContext&)
            {
                guest::FloatingState kept;
                guest::SaveFloatingState(kept);
                volatile long double values[8] = { 1.5L, 2.5L, 3.5L, 4.5L, 5.5L, 6.5L, 7.5L, 8.5L };
                long double result = 1;
                for (const volatile long double& value : values)
                {
                    result *= value;
                }
                product = result;
                guest::LoadFloatingState(kept);
            });
            BJIT_CHECK(eaxOf(run(recompiler)) == 0x12345678);
            // 1.5 * 2.5 * ... * 8.5, which a full x87 would have made a NaN.
            BJIT_CHECK(product > 134607.0L && product < 134607.2L);
        });

        const TestCase s_FloatingStateEmptied("A hook empties MMX's state the guest no longer needs, to use the x87", []
        {
            constexpr std::uint8_t main[] = {
                0x0F, 0xEF, 0xC0, // pxor mm0, mm0
                0x90,             // nop (hooked)
                0xD9, 0xE8,       // fld1
                0x50,             // push eax
                0xDB, 0x1C, 0x24, // fistp dword [esp]
                0x58,             // pop eax
                0xC3,             // ret
            };
            guest::Machine recompiler = loadCode(main);
            volatile long double product = 0;
            recompiler.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 3, [&](hook::InstructionContext&)
            {
                guest::EmptyFloatingState();
                volatile long double values[8] = { 1.5L, 2.5L, 3.5L, 4.5L, 5.5L, 6.5L, 7.5L, 8.5L };
                long double result = 1;
                for (const volatile long double& value : values)
                {
                    result *= value;
                }
                product = result;
            });
            // The guest's own x87 works after it too, as it would after EMMS.
            BJIT_CHECK(eaxOf(run(recompiler)) == 1);
            BJIT_CHECK(product > 134607.0L && product < 134607.2L);
        });

        const TestCase s_FloatingStateLogged("Instruction hooks that find the x87 in use are logged, MMX's state as such", []
        {
            constexpr std::uint8_t main[] = {
                0xD9, 0xE8,       // fld1
                0x90,             // nop (hooked: one value)
                0xDD, 0xD8,       // fstp st(0)
                0x90,             // nop (hooked: the x87 empty)
                0x0F, 0xEF, 0xC0, // pxor mm0, mm0
                0x90,             // nop (hooked: MMX's state)
                0x0F, 0x77,       // emms
                0xC3,             // ret
            };
            guest::Machine recompiler = loadCode(main);
            std::mutex mutex;
            std::vector<std::string> lines;
            recompiler.SetLog([&](LogCategory, std::string_view line)
            {
                std::scoped_lock lock(mutex);
                lines.emplace_back(line);
            }, static_cast<LogCategories>(LogCategory::Hooks));
            for (const guest::Address hooked : { SyntheticXBE::TextAddress + 2, SyntheticXBE::TextAddress + 5, SyntheticXBE::TextAddress + 9 })
            {
                recompiler.GetHookManager().HookInstruction(hooked, [](hook::InstructionContext&)
                {
                });
            }
            run(recompiler);
            if (!logBuilt())
            {
                BJIT_CHECK(lines.empty());
                return;
            }
            const std::vector<std::string> expected = {
                "Hook 0x00011002: the x87 in use, registers 10000000 hold values, TOP 7",
                "Hook 0x00011009: the x87 in use, registers 11111111 hold values, TOP 0, as MMX leaves it",
            };
            BJIT_CHECK(lines == expected);
        });
#endif

        const TestCase s_FunctionHook("A function hook runs the guest's function as its original", []
        {
            guest::Machine recompiler = loadCode(s_CallAdd, s_Add);
            std::optional<guest::CallStatus> status;
            recompiler.GetHookManager().HookFunction(s_FunctionAddress, [&](guest::CallFrame& frame)
            {
                BJIT_CHECK(frame.GetFunction() == s_FunctionAddress);
                const guest::CallResult result = frame.CallOriginal();
                status = result.Status;
                frame.SetResult(result.EAX * 2);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(eaxOf(run(recompiler)) == 22);
            BJIT_CHECK(status == guest::CallStatus::Returned);
        });

#if defined(__x86_64__) || defined(_M_X64)
        const TestCase s_LeanFunctionHook("A function hook that keeps nothing runs with the guest's control words, and its original", []
        {
            constexpr std::uint8_t main[] = {
                0x68, 0x80, 0x9F, 0x00, 0x00,       // push 0x9f80: flush to zero
                0x0F, 0xAE, 0x14, 0x24,             // ldmxcsr [esp]
                0x59,                               // pop ecx
                0x6A, 0x06,                         // push 6
                0x6A, 0x05,                         // push 5
                0xE8, 0x2D, 0x00, 0x00, 0x00,       // call add
                0x83, 0xC4, 0x08,                   // add esp, 8
                0xC3,                               // ret
            };
            guest::Machine recompiler = loadCode(main, s_Add);
            std::optional<std::uint32_t> control;
            std::optional<guest::CallStatus> status;
            constexpr guest::BindingTraits none{ .KeepXMM = false, .UseHostControl = false, .KeepFlags = false };
            recompiler.GetHookManager().HookFunction(s_FunctionAddress, [&](guest::CallFrame& frame)
            {
                control = _mm_getcsr();
                const guest::CallResult result = frame.CallOriginal();
                status = result.Status;
                frame.SetResult(result.EAX * 2);
            }, guest::CallingConvention::Cdecl, 2, none);
            BJIT_CHECK(eaxOf(run(recompiler)) == 22);
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(control == 0x9F80u);
        });
#endif

        const TestCase s_Chain("Function hooks chain, each calling the one before it", []
        {
            guest::Machine recompiler = loadCode(s_CallAdd, s_Add);
            hook::Manager& hooks = recompiler.GetHookManager();
            const hook::ID inner = hooks.HookFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);
            const hook::ID outer = hooks.HookFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX * 2);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK((hooks.GetFunctionHooksAt(s_FunctionAddress) == std::vector{ outer, inner }));
            BJIT_CHECK(eaxOf(run(recompiler)) == 24);

            BJIT_CHECK(hooks.Unhook(outer));
            BJIT_CHECK(eaxOf(run(recompiler)) == 12);
            BJIT_CHECK(hooks.Unhook(inner));
            BJIT_CHECK(eaxOf(run(recompiler)) == 11);
        });

        const TestCase s_HookOverBinding("A function hook over a bound host function calls it as its original", []
        {
            guest::Machine recompiler = loadCode(s_CallAdd, s_Add);
            recompiler.BindFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetArgument(0) * frame.GetArgument(1));
            }, guest::CallingConvention::Cdecl, 2);
            recompiler.GetHookManager().HookFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(eaxOf(run(recompiler)) == 31);
        });

        const TestCase s_Return("A return hook sees the result and the arguments", []
        {
            guest::Machine recompiler = loadCode(s_CallAdd, s_Add);
            std::optional<std::uint32_t> first;
            recompiler.GetHookManager().HookReturn(s_FunctionAddress, [&](guest::CallFrame& frame)
            {
                first = frame.GetArgument(0);
                frame.SetResult(frame.GetRegister(guest::Register::EAX) + 100);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(eaxOf(run(recompiler)) == 111);
            BJIT_CHECK(first == 5u);
        });

        const TestCase s_IndirectAfterOriginal("Indirect calls reach a hooked function's hook also once its code has run", []
        {
            constexpr std::uint8_t main[] = {
                0xB9, 0x40, 0x10, 0x01, 0x00,       // mov ecx, add
                0x6A, 0x06,                         // push 6
                0x6A, 0x05,                         // push 5
                0xFF, 0xD1,                         // call ecx
                0x89, 0xC6,                         // mov esi, eax
                0xFF, 0xD1,                         // call ecx
                0x83, 0xC4, 0x08,                   // add esp, 8
                0x01, 0xF0,                         // add eax, esi
                0xC3,                               // ret
            };
            static_assert(s_FunctionAddress == 0x11040);
            guest::Machine recompiler = loadCode(main, s_Add);
            recompiler.GetHookManager().HookFunction(s_FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX * 2);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(eaxOf(run(recompiler)) == 44);
        });

        const TestCase s_WaitForHooks("A wait for hooks lasts while a thread is in a hook removed, its caller's own hooks aside", []
        {
            using namespace std::chrono_literals;
            guest::Machine recompiler = loadCode(s_CallAdd, s_Add);
            hook::Manager& hooks = recompiler.GetHookManager();
            BJIT_CHECK(hooks.WaitForHooks(0ms));

            std::atomic<bool> entered = false;
            std::atomic<bool> release = false;
            std::optional<bool> ownWait;
            auto held = std::make_shared<int>(0);
            const std::weak_ptr<int> watched = held;
            const hook::ID id = hooks.HookFunction(s_FunctionAddress, [&, held = std::move(held)](guest::CallFrame& frame)
            {
                // The thread's own hook does not hold its wait.
                ownWait = hooks.WaitForHooks(0ms);
                entered = true;
                while (!release)
                {
                    std::this_thread::yield();
                }
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);

            std::optional<guest::StopInfo> stop;
            std::thread guest([&]
            {
                stop = run(recompiler);
            });
            while (!entered)
            {
                std::this_thread::yield();
            }
            BJIT_CHECK(hooks.Unhook(id));
            BJIT_CHECK(!hooks.WaitForHooks(20ms));
            // Kept while a thread may run it.
            BJIT_CHECK(!watched.expired());
            release = true;
            BJIT_CHECK(hooks.WaitForHooks(10s));
            // Then the hook's function goes, with what it holds.
            BJIT_CHECK(watched.expired());
            guest.join();
            BJIT_CHECK(ownWait == true);
            BJIT_CHECK(eaxOf(stop) == 12);
            // Removed, the hook no longer runs.
            BJIT_CHECK(eaxOf(run(recompiler)) == 11);
        });

        const TestCase s_WaitInHook("A wait from inside a hook keeps the functions of the hooks removed", []
        {
            using namespace std::chrono_literals;
            guest::Machine recompiler = loadCode(s_CallAdd, s_Add);
            hook::Manager& hooks = recompiler.GetHookManager();
            auto held = std::make_shared<int>(0);
            const std::weak_ptr<int> watched = held;
            std::optional<hook::ID> self;
            std::optional<bool> kept;
            self = hooks.HookFunction(s_FunctionAddress, [&, held = std::move(held)](guest::CallFrame& frame)
            {
                // The hook removes itself, which it still runs.
                BJIT_CHECK(hooks.Unhook(*self));
                BJIT_CHECK(hooks.WaitForHooks(0ms));
                kept = !watched.expired();
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(eaxOf(run(recompiler)) == 12);
            BJIT_CHECK(kept == true);
            BJIT_CHECK(!watched.expired());
            // From no hook, it goes.
            BJIT_CHECK(hooks.WaitForHooks(0ms));
            BJIT_CHECK(watched.expired());
            BJIT_CHECK(eaxOf(run(recompiler)) == 11);
        });

        const TestCase s_WriteCode("Written code runs once retranslated", []
        {
            guest::Machine recompiler = loadCode(s_AddTwo);
            BJIT_CHECK(eaxOf(run(recompiler)) == 3);
            BJIT_CHECK(recompiler.GetTranslationAt(SyntheticXBE::TextAddress).has_value());
            constexpr std::uint8_t addSeven[] = { 0x83, 0xC0, 0x07 };
            BJIT_CHECK(recompiler.WriteCode(s_Hooked, addSeven));
            BJIT_CHECK(!recompiler.GetTranslationAt(SyntheticXBE::TextAddress).has_value());
            BJIT_CHECK(eaxOf(run(recompiler)) == 8);

            const auto translation = recompiler.GetTranslationAt(SyntheticXBE::TextAddress);
            BJIT_CHECK(translation && translation->Instructions == 4);
            BJIT_CHECK(translation && recompiler.GetGuestAddressAt(translation->Code) == SyntheticXBE::TextAddress);
            const auto instruction = recompiler.Disassemble(s_Hooked);
            BJIT_CHECK(instruction && instruction->Length == 3 && instruction->Text == "add eax, 0x07");
            BJIT_CHECK(recompiler.WriteCode(SyntheticXBE::DataAddress + 0x4000, addSeven).error().Code == ErrorCode::InvalidArgument);
        });
    }
}
