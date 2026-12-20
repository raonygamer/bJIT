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
#include <immintrin.h>
#endif

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Where LoadCode puts the function, 0x40 into .text.
        constexpr guest::Address FunctionAddress = SyntheticXBE::TextAddress + 0x40;

        /// cdecl: the sum of its two arguments; clears EBX.
        constexpr std::uint8_t Add[] = {
            0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp+4]
            0x03, 0x44, 0x24, 0x08,             // add eax, [esp+8]
            0x31, 0xDB,                         // xor ebx, ebx
            0xC3,                               // ret
        };

        /// Calls the add function with 5 and 6, directly, at FunctionAddress.
        constexpr std::uint8_t CallAdd[] = {
            0x6A, 0x06,                         // push 6
            0x6A, 0x05,                         // push 5
            0xE8, 0x37, 0x00, 0x00, 0x00,       // call add
            0x83, 0xC4, 0x08,                   // add esp, 8
            0xC3,                               // ret
        };

        /// Loads code as the entry point of a synthetic image, and a function at
        /// FunctionAddress, without running them.
        ///
        /// @param main The entry point's machine code, at most 0x40 bytes.
        /// @param function The function's machine code, if any.
        /// @return The machine, with the image loaded or a failed check recorded.
        guest::Machine LoadCode(std::span<const std::uint8_t> main, std::span<const std::uint8_t> function = {})
        {
            std::array<std::uint8_t, SyntheticXBE::TextSize> code{};
            std::ranges::copy(main, code.begin());
            std::ranges::copy(function, code.begin() + 0x40);
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(code)).value()));
            return machine;
        }

        /// Runs the image loaded, checking that its thread exits.
        ///
        /// @param machine The machine with the image loaded.
        /// @return Where the run stopped, or nothing where it failed.
        std::optional<guest::StopInfo> Run(guest::Machine& machine)
        {
            auto stop = machine.Run();
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            return stop ? std::optional(*stop) : std::nullopt;
        }

        /// Gives EAX at a stop, to compare with what the code should leave there.
        ///
        /// @param stop The stop, or nothing where the run failed.
        /// @return EAX, or 0xDEADBEEF where there is no stop.
        std::uint32_t EAXOf(const std::optional<guest::StopInfo>& stop)
        {
            return stop ? stop->Registers.EAX : 0xDEADBEEF;
        }

        /// Adds 1 and 2 into EAX and EBX, with the add at Hooked.
        constexpr std::uint8_t AddTwo[] = {
            0xB8, 0x01, 0x00, 0x00, 0x00,       // mov eax, 1
            0x83, 0xC0, 0x02,                   // add eax, 2 (hooked)
            0x89, 0xC3,                         // mov ebx, eax
            0xC3,                               // ret
        };
        /// The address of AddTwo's add, which the tests hook.
        constexpr guest::Address Hooked = SyntheticXBE::TextAddress + 5;

        const TestCase ChangedFlags("An instruction hook can replace the arithmetic flags before the guest reads them", []
        {
            constexpr std::uint8_t code[] = {
                0x31, 0xC0,                     // xor eax, eax
                0x90,                           // nop (hooked)
                0x9C,                           // pushfd
                0x58,                           // pop eax
                0xC3,                           // ret
            };
            auto machine = LoadCode(code);
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 2, [](hook::InstructionContext& context)
            {
                auto& flags = context.GetFlags();
                flags = (flags & ~0x8d5u) | 0x891u;
            });
            BJIT_CHECK((EAXOf(Run(machine)) & 0x8d5u) == 0x891u);
        });

        const TestCase GuestControl("An instruction hook reads the guest's x87 rounding mode without changing it", []
        {
            constexpr std::uint8_t code[] = {
                0x68, 0x7F, 0x06, 0x00, 0x00,   // push 0x067F (double precision, round down)
                0xD9, 0x2C, 0x24,               // fldcw [esp]
                0x90,                           // nop (hooked)
                0xD9, 0x3C, 0x24,               // fnstcw [esp]
                0x58,                           // pop eax
                0xC3,                           // ret
            };
            guest::Machine machine = LoadCode(code);
            std::uint16_t seen = 0;
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 8, [&](hook::InstructionContext& context)
            {
                seen = context.GetFPUControl();
            });
            BJIT_CHECK(EAXOf(Run(machine)) == 0x067F);
            BJIT_CHECK(seen == 0x067F);
        });

        const TestCase Registers("An instruction hook sees and changes the guest's registers before the instruction", []
        {
            guest::Machine machine = LoadCode(AddTwo);
            std::optional<std::uint32_t> seen;
            std::optional<guest::Address> next;
            machine.GetHookManager().HookInstruction(Hooked, [&](hook::InstructionContext& context)
            {
                seen = context.GetRegister(guest::Register::EAX);
                next = context.GetNextAddress();
                context.GetRegister(guest::Register::EAX) = 10;
            });
            const auto stop = Run(machine);
            BJIT_CHECK(seen == 1u);
            BJIT_CHECK(next == Hooked + 3);
            BJIT_CHECK(EAXOf(stop) == 12);
            BJIT_CHECK(stop && stop->Registers.EBX == 12);
        });

        const TestCase Order("Hooks on one instruction run in the order they were added", []
        {
            guest::Machine machine = LoadCode(AddTwo);
            hook::Manager& hooks = machine.GetHookManager();
            const hook::ID first = hooks.HookInstruction(Hooked, [](hook::InstructionContext& context)
            {
                context.GetRegister(guest::Register::EAX) = 3;
            });
            const hook::ID second = hooks.HookInstruction(Hooked, [](hook::InstructionContext& context)
            {
                context.GetRegister(guest::Register::EAX) *= 5;
            });
            BJIT_CHECK((hooks.GetInstructionHooksAt(Hooked) == std::vector{ first, second }));
            BJIT_CHECK(EAXOf(Run(machine)) == 17);
        });

        const TestCase Skip("An instruction hook skips the instruction or goes elsewhere", []
        {
            constexpr std::uint8_t Main[] = {
                0xB8, 0x01, 0x00, 0x00, 0x00,       // mov eax, 1
                0x83, 0xC0, 0x02,                   // add eax, 2 (hooked)
                0x83, 0xC0, 0x04,                   // add eax, 4
                0xC3,                               // ret
            };
            constexpr std::uint8_t Elsewhere[] = {
                0xB8, 0x63, 0x00, 0x00, 0x00,       // mov eax, 99
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Main, Elsewhere);
            const hook::ID skip = machine.GetHookManager().HookInstruction(Hooked, [](hook::InstructionContext& context)
            {
                context.Skip();
            });
            BJIT_CHECK(EAXOf(Run(machine)) == 5);

            BJIT_CHECK(machine.GetHookManager().Unhook(skip));
            machine.GetHookManager().HookInstruction(Hooked, [](hook::InstructionContext& context)
            {
                context.ContinueAt(FunctionAddress);
            });
            BJIT_CHECK(EAXOf(Run(machine)) == 99);
        });

        const TestCase HookComparison("Inspection separates hook setup from the guest instruction", []
        {
            auto machine = LoadCode(AddTwo);
            unsigned calls = 0;
            machine.GetHookManager().HookInstruction(Hooked, [&](hook::InstructionContext&)
            {
                ++calls;
            });
            constexpr auto Entry = SyntheticXBE::TextAddress;
            BJIT_CHECK(machine.EmitBlock(Entry));
            guest::TranslationView plain = {};
            const auto view = machine.InspectTranslation(Entry, false, &plain);
            BJIT_CHECK(view && view->Changes.size() == 1 && view->Changes[0].Stage == guest::TranslationStage::Hook);
            BJIT_CHECK(view->Changes[0].HostBytes && view->Changes[0].HostBytes == view->Instructions[2].first - plain.Instructions[2].first);
            const auto start = view->Instructions[1].first + view->Changes[0].HostBytes;
            BJIT_CHECK(std::equal(plain.Code.begin() + plain.Instructions[1].first, plain.Code.begin() + plain.Instructions[2].first, view->Code.begin() + start));
            BJIT_CHECK(calls == 0 && EAXOf(Run(machine)) == 3 && calls == 1);
        });

        const TestCase Unhook("An instruction left without hooks runs as before", []
        {
            guest::Machine machine = LoadCode(AddTwo);
            const hook::ID id = machine.GetHookManager().HookInstruction(Hooked, [](hook::InstructionContext& context)
            {
                context.GetRegister(guest::Register::EAX) = 10;
            });
            BJIT_CHECK(EAXOf(Run(machine)) == 12);
            auto& manager = machine.GetHookManager();
            BJIT_CHECK(manager.SetEnabled(id, false));
            BJIT_CHECK(EAXOf(Run(machine)) == 3);
            const auto installed = manager.GetHooks();
            BJIT_CHECK(installed.size() == 1 && installed[0].ID == id && installed[0].Instruction && !installed[0].Enabled);
            BJIT_CHECK(manager.SetEnabled(id, true));
            BJIT_CHECK(EAXOf(Run(machine)) == 12);
            BJIT_CHECK(manager.SetEnabled(id, false));
            BJIT_CHECK(machine.GetHookManager().Unhook(id));
            BJIT_CHECK(!manager.SetEnabled(id, true));
            BJIT_CHECK(manager.GetHooks().empty());
            BJIT_CHECK(machine.GetHookManager().GetInstructionHooksAt(Hooked).empty());
            BJIT_CHECK(EAXOf(Run(machine)) == 3);
            BJIT_CHECK(machine.GetHookManager().Unhook(id).error().Code == ErrorCode::NotFound);
        });

        const TestCase CallFromInstruction("An instruction hook calls guest code and the thread goes on as it was", []
        {
            constexpr std::uint8_t Main[] = {
                0xBB, 0x33, 0x00, 0x00, 0x00,       // mov ebx, 0x33
                0xB8, 0x00, 0x00, 0x00, 0x00,       // mov eax, 0
                0x83, 0xC0, 0x01,                   // add eax, 1 (hooked)
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Main, Add);
            std::optional<guest::CallStatus> status;
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 10, [&](hook::InstructionContext& context)
            {
                const std::array<std::uint32_t, 2> arguments = { 5, 6 };
                const guest::CallResult result = context.Call(FunctionAddress, arguments);
                status = result.Status;
                context.GetRegister(guest::Register::EAX) = result.EAX;
            });
            const auto stop = Run(machine);
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(EAXOf(stop) == 12);
            BJIT_CHECK(stop && stop->Registers.EBX == 0x33);
        });

#if defined(__x86_64__) || defined(_M_X64)
        // x87 is translated on x86-64 hosts only. Host code leaves the guest's x87 registers
        // as it finds them, and may use those free.
        const TestCase FloatingState("The x87 stack the hooked instruction sees survives hooks that use its free registers", []
        {
            constexpr std::uint8_t Main[] = {
                0xD9, 0xE8,                         // fld1
                0xD9, 0xE8,                         // fld1 (hooked)
                0xDE, 0xC1,                         // faddp st(1), st
                0x50,                               // push eax
                0xDB, 0x1C, 0x24,                   // fistp dword [esp]
                0x58,                               // pop eax
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Main);
            volatile long double product = 0;
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 2, [&](hook::InstructionContext&)
            {
                volatile long double values[8] = { 1.5L, 2.5L, 3.5L, 4.5L, 5.5L, 6.5L, 7.5L, 8.5L };
                long double result = 1;
                for (const volatile long double& value : values)
                {
                    result *= value;
                }
                product = result;
            });
            BJIT_CHECK(EAXOf(Run(machine)) == 2);
            BJIT_CHECK(product > 1);
        });

        /// Reads the abridged x87 tag byte even on hosts where long double uses SSE.
        /// @return A set bit for each occupied physical register.
        std::uint8_t GetX87Tags()
        {
            alignas(16) std::array<std::uint8_t, 512> area{};
            _fxsave64(area.data());
            return area[4];
        }

        const TestCase FloatingStateKept("A hook keeps MMX's state aside to use the x87, and puts it back", []
        {
            constexpr std::uint8_t Main[] = {
                0xB8, 0x78, 0x56, 0x34, 0x12, // mov eax, 0x12345678
                0x0F, 0x6E, 0xC0,             // movd mm0, eax
                0x31, 0xC0,                   // xor eax, eax
                0x90,                         // nop (hooked)
                0x0F, 0x7E, 0xC0,             // movd eax, mm0
                0x0F, 0x77,                   // emms
                0xC3,                         // ret
            };
            guest::Machine machine = LoadCode(Main);
            volatile long double product = 0;
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 10, [&](hook::InstructionContext&)
            {
                guest::FloatingState kept;
                BJIT_CHECK(GetX87Tags() == 0xFF);
                guest::SaveFloatingState(kept);
                BJIT_CHECK(GetX87Tags() == 0);
                volatile long double values[8] = { 1.5L, 2.5L, 3.5L, 4.5L, 5.5L, 6.5L, 7.5L, 8.5L };
                long double result = 1;
                for (const volatile long double& value : values)
                {
                    result *= value;
                }
                product = result;
                guest::LoadFloatingState(kept);
                BJIT_CHECK(GetX87Tags() == 0xFF);
            });
            BJIT_CHECK(EAXOf(Run(machine)) == 0x12345678);
            // 1.5 * 2.5 * ... * 8.5, which a full x87 would have made a NaN.
            BJIT_CHECK(product > 134607.0L && product < 134607.2L);
        });

        const TestCase FloatingStateEmptied("A hook empties MMX's state the guest no longer needs, to use the x87", []
        {
            constexpr std::uint8_t Main[] = {
                0x0F, 0xEF, 0xC0, // pxor mm0, mm0
                0x90,             // nop (hooked)
                0xD9, 0xE8,       // fld1
                0x50,             // push eax
                0xDB, 0x1C, 0x24, // fistp dword [esp]
                0x58,             // pop eax
                0xC3,             // ret
            };
            guest::Machine machine = LoadCode(Main);
            volatile long double product = 0;
            machine.GetHookManager().HookInstruction(SyntheticXBE::TextAddress + 3, [&](hook::InstructionContext&)
            {
                BJIT_CHECK(GetX87Tags() == 0xFF);
                guest::EmptyFloatingState();
                BJIT_CHECK(GetX87Tags() == 0);
                volatile long double values[8] = { 1.5L, 2.5L, 3.5L, 4.5L, 5.5L, 6.5L, 7.5L, 8.5L };
                long double result = 1;
                for (const volatile long double& value : values)
                {
                    result *= value;
                }
                product = result;
            });
            // The guest's own x87 works after it too, as it would after EMMS.
            BJIT_CHECK(EAXOf(Run(machine)) == 1);
            BJIT_CHECK(product > 134607.0L && product < 134607.2L);
        });

        const TestCase FloatingStateLogged("Instruction hooks that find the x87 in use are logged, MMX's state as such", []
        {
            constexpr std::uint8_t Main[] = {
                0xD9, 0xE8,       // fld1
                0x90,             // nop (hooked: one value)
                0xDD, 0xD8,       // fstp st(0)
                0x90,             // nop (hooked: the x87 empty)
                0x0F, 0xEF, 0xC0, // pxor mm0, mm0
                0x90,             // nop (hooked: MMX's state)
                0x0F, 0x77,       // emms
                0xC3,             // ret
            };
            guest::Machine machine = LoadCode(Main);
            std::mutex mutex;
            std::vector<std::string> lines;
            machine.SetLog([&](LogCategory, std::string_view line)
            {
                std::scoped_lock lock(mutex);
                lines.emplace_back(line);
            }, static_cast<LogCategories>(LogCategory::Hooks));
            for (const guest::Address hooked : { SyntheticXBE::TextAddress + 2, SyntheticXBE::TextAddress + 5, SyntheticXBE::TextAddress + 9 })
            {
                machine.GetHookManager().HookInstruction(hooked, [](hook::InstructionContext&)
                {
                });
            }
            Run(machine);
            if (!LogBuilt())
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

        const TestCase FunctionHook("A function hook runs the guest's function as its original", []
        {
            guest::Machine machine = LoadCode(CallAdd, Add);
            std::optional<guest::CallStatus> status;
            machine.GetHookManager().HookFunction(FunctionAddress, [&](guest::CallFrame& frame)
            {
                BJIT_CHECK(frame.GetFunction() == FunctionAddress);
                const guest::CallResult result = frame.CallOriginal();
                status = result.Status;
                frame.SetResult(result.EAX * 2);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(EAXOf(Run(machine)) == 22);
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(std::ranges::any_of(machine.GetTranslations(), [](const guest::Translation& block)
            {
                return block.Entry == FunctionAddress && block.Bypass;
            }));
        });

#if defined(__x86_64__) || defined(_M_X64)
        const TestCase LeanFunctionHook("A function hook that keeps nothing runs with the guest's control words, and its original", []
        {
            constexpr std::uint8_t Main[] = {
                0x68, 0x80, 0x9F, 0x00, 0x00,       // push 0x9f80: flush to zero
                0x0F, 0xAE, 0x14, 0x24,             // ldmxcsr [esp]
                0x59,                               // pop ecx
                0x6A, 0x06,                         // push 6
                0x6A, 0x05,                         // push 5
                0xE8, 0x2D, 0x00, 0x00, 0x00,       // call add
                0x83, 0xC4, 0x08,                   // add esp, 8
                0xC3,                               // ret
            };
            guest::Machine machine = LoadCode(Main, Add);
            std::optional<std::uint32_t> control;
            std::optional<guest::CallStatus> status;
            constexpr guest::BindingTraits None{ .KeepXMM = false, .UseHostControl = false, .KeepFlags = false };
            machine.GetHookManager().HookFunction(FunctionAddress, [&](guest::CallFrame& frame)
            {
                control = _mm_getcsr();
                const guest::CallResult result = frame.CallOriginal();
                status = result.Status;
                frame.SetResult(result.EAX * 2);
            }, guest::CallingConvention::Cdecl, 2, None);
            BJIT_CHECK(EAXOf(Run(machine)) == 22);
            BJIT_CHECK(status == guest::CallStatus::Returned);
            BJIT_CHECK(control == 0x9F80u);
        });
#endif

        const TestCase Chain("Function hooks chain, each calling the one before it", []
        {
            guest::Machine machine = LoadCode(CallAdd, Add);
            hook::Manager& hooks = machine.GetHookManager();
            const hook::ID inner = hooks.HookFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);
            const hook::ID outer = hooks.HookFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX * 2);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK((hooks.GetFunctionHooksAt(FunctionAddress) == std::vector{ outer, inner }));
            BJIT_CHECK(EAXOf(Run(machine)) == 24);

            BJIT_CHECK(hooks.SetEnabled(inner, false));
            BJIT_CHECK(EAXOf(Run(machine)) == 22);
            BJIT_CHECK(hooks.SetEnabled(outer, false));
            BJIT_CHECK(EAXOf(Run(machine)) == 11);
            BJIT_CHECK(hooks.SetEnabled(outer, true));
            BJIT_CHECK(hooks.SetEnabled(inner, true));
            BJIT_CHECK((hooks.GetFunctionHooksAt(FunctionAddress) == std::vector{ outer, inner }));
            BJIT_CHECK(EAXOf(Run(machine)) == 24);
            BJIT_CHECK(hooks.Unhook(outer));
            BJIT_CHECK(EAXOf(Run(machine)) == 12);
            BJIT_CHECK(hooks.Unhook(inner));
            BJIT_CHECK(EAXOf(Run(machine)) == 11);
        });

        const TestCase HookOverBinding("A function hook over a bound host function calls it as its original", []
        {
            guest::Machine machine = LoadCode(CallAdd, Add);
            machine.BindFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetArgument(0) * frame.GetArgument(1));
            }, guest::CallingConvention::Cdecl, 2);
            const auto id = machine.GetHookManager().HookFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(EAXOf(Run(machine)) == 31);
            BJIT_CHECK(machine.GetHookManager().SetEnabled(id, false));
            BJIT_CHECK(EAXOf(Run(machine)) == 30);
            BJIT_CHECK(machine.GetHookManager().SetEnabled(id, true));
            BJIT_CHECK(EAXOf(Run(machine)) == 31);
        });

        const TestCase Return("A return hook sees the result and the arguments", []
        {
            guest::Machine machine = LoadCode(CallAdd, Add);
            std::optional<std::uint32_t> first;
            machine.GetHookManager().HookReturn(FunctionAddress, [&](guest::CallFrame& frame)
            {
                first = frame.GetArgument(0);
                frame.SetResult(frame.GetRegister(guest::Register::EAX) + 100);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(EAXOf(Run(machine)) == 111);
            BJIT_CHECK(first == 5u);
        });

        const TestCase IndirectAfterOriginal("Indirect calls reach a hooked function's hook also once its code has run", []
        {
            constexpr std::uint8_t Main[] = {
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
            static_assert(FunctionAddress == 0x11040);
            guest::Machine machine = LoadCode(Main, Add);
            machine.GetHookManager().HookFunction(FunctionAddress, [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.CallOriginal().EAX * 2);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(EAXOf(Run(machine)) == 44);
        });

        const TestCase WaitForHooks("A wait for hooks lasts while a thread is in a hook removed, its caller's own hooks aside", []
        {
            using namespace std::chrono_literals;
            guest::Machine machine = LoadCode(CallAdd, Add);
            hook::Manager& hooks = machine.GetHookManager();
            BJIT_CHECK(hooks.WaitForHooks(0ms));

            std::atomic<bool> entered = false;
            std::atomic<bool> release = false;
            std::optional<bool> ownWait;
            auto held = std::make_shared<int>(0);
            const std::weak_ptr<int> watched = held;
            const hook::ID id = hooks.HookFunction(FunctionAddress, [&, held = std::move(held)](guest::CallFrame& frame)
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
                stop = Run(machine);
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
            BJIT_CHECK(EAXOf(stop) == 12);
            // Removed, the hook no longer runs.
            BJIT_CHECK(EAXOf(Run(machine)) == 11);
        });

        const TestCase WaitInHook("A wait from inside a hook keeps the functions of the hooks removed", []
        {
            using namespace std::chrono_literals;
            guest::Machine machine = LoadCode(CallAdd, Add);
            hook::Manager& hooks = machine.GetHookManager();
            auto held = std::make_shared<int>(0);
            const std::weak_ptr<int> watched = held;
            std::optional<hook::ID> self;
            std::optional<bool> kept;
            self = hooks.HookFunction(FunctionAddress, [&, held = std::move(held)](guest::CallFrame& frame)
            {
                // The hook removes itself, which it still runs.
                BJIT_CHECK(hooks.Unhook(*self));
                BJIT_CHECK(hooks.WaitForHooks(0ms));
                kept = !watched.expired();
                frame.SetResult(frame.CallOriginal().EAX + 1);
            }, guest::CallingConvention::Cdecl, 2);
            BJIT_CHECK(EAXOf(Run(machine)) == 12);
            BJIT_CHECK(kept == true);
            BJIT_CHECK(!watched.expired());
            // From no hook, it goes.
            BJIT_CHECK(hooks.WaitForHooks(0ms));
            BJIT_CHECK(watched.expired());
            BJIT_CHECK(EAXOf(Run(machine)) == 11);
        });

        const TestCase RelinkBranch("A conditional branch relinks each destination independently", []
        {
            constexpr std::uint8_t Code[] = {
                0xB9, 0x08, 0x00, 0x00, 0x00, // mov ecx, 8
                0x31, 0xC0,                   // xor eax, eax
                0xEB, 0x06,                   // jmp again
                0x83, 0xC0, 0x03,             // even: add eax, 3
                0x49,                         // next: dec ecx
                0x74, 0x18,                   // jz done
                0xF6, 0xC1, 0x01,             // again: test cl, 1
                0x74, 0xF5,                   // jz even
                // Keep both writes outside the last branch's conservative 15-byte extent.
                0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                0x83, 0xC0, 0x01,             // add eax, 1
                0xEB, 0xE5,                   // jmp next
                0xC3,                         // ret
            };
            guest::Machine machine = LoadCode(Code);
            BJIT_CHECK(EAXOf(Run(machine)) == 16);
            constexpr std::uint8_t AddFive[] = { 0x83, 0xC0, 0x05 };
            BJIT_CHECK(machine.WriteCode(SyntheticXBE::TextAddress + 9, AddFive));
            BJIT_CHECK(machine.GetTranslationAt(SyntheticXBE::TextAddress + 15).has_value());
            BJIT_CHECK(EAXOf(Run(machine)) == 24);
            BJIT_CHECK(machine.WriteCode(SyntheticXBE::TextAddress + 34, AddFive));
            BJIT_CHECK(machine.GetTranslationAt(SyntheticXBE::TextAddress + 15).has_value());
            BJIT_CHECK(EAXOf(Run(machine)) == 40);
        });

        const TestCase WriteFallthrough("Changing a conditional fallthrough invalidates its translation", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 1, 0, 0, 0,   // mov eax, 1
                0x0F, 0x57, 0xC0,  // xorps xmm0, xmm0
                0x0F, 0x2F, 0xC0,  // comiss xmm0, xmm0
                0x72, 0x03,        // jb done
                0x83, 0xC0, 2,     // add eax, 2
                0xC3,              // done: ret
            };
            guest::Machine machine = LoadCode(Code);
            BJIT_CHECK(EAXOf(Run(machine)) == 3);
            constexpr std::uint8_t Five[] = { 5 };
            BJIT_CHECK(machine.WriteCode(SyntheticXBE::TextAddress + 15, Five));
            BJIT_CHECK(EAXOf(Run(machine)) == 6);
        });

        const TestCase WriteCode("Written code runs once retranslated", []
        {
            guest::Machine machine = LoadCode(AddTwo);
            BJIT_CHECK(EAXOf(Run(machine)) == 3);
            BJIT_CHECK(machine.GetTranslationAt(SyntheticXBE::TextAddress).has_value());
            const auto blocks = machine.GetTranslations();
            BJIT_CHECK(std::ranges::is_sorted(blocks, {}, &guest::Translation::Entry));
            BJIT_CHECK(std::ranges::find(blocks, SyntheticXBE::TextAddress, &guest::Translation::Entry) != blocks.end());
            constexpr std::uint8_t AddSeven[] = { 0x83, 0xC0, 0x07 };
            BJIT_CHECK(machine.WriteCode(Hooked, AddSeven));
            const auto remaining = machine.GetTranslations();
            BJIT_CHECK(std::ranges::find(remaining, SyntheticXBE::TextAddress, &guest::Translation::Entry) == remaining.end());
            BJIT_CHECK(!machine.GetTranslationAt(SyntheticXBE::TextAddress).has_value());
            BJIT_CHECK(EAXOf(Run(machine)) == 8);

            const auto translation = machine.GetTranslationAt(SyntheticXBE::TextAddress);
            BJIT_CHECK(translation && translation->Instructions == 4);
            BJIT_CHECK(translation && machine.GetGuestAddressAt(translation->Code) == SyntheticXBE::TextAddress);
            const auto instruction = machine.Disassemble(Hooked);
            BJIT_CHECK(instruction && instruction->Length == 3 && instruction->Text == "add eax, 0x07");
            BJIT_CHECK(machine.WriteCode(SyntheticXBE::DataAddress + 0x4000, AddSeven).error().Code == ErrorCode::InvalidArgument);
        });
    }
}
