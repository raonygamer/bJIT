#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/guest/Machine.hpp>

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Adds 1 and 2 into EAX and EBX, with the add at Watched.
        constexpr std::uint8_t Code[] = {
            0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
            0x83, 0xC0, 0x02,             // add eax, 2 (watched)
            0x89, 0xC3,                   // mov ebx, eax
            0xC3,                         // ret
        };
        /// The address of Code's add, which the tests watch.
        constexpr guest::Address Watched = SyntheticXBE::TextAddress + 5;
#if defined(__aarch64__)
        /// One A64 NOP.
        constexpr std::uint8_t NoOp[PatchPointSize] = { 0x1F, 0x20, 0x03, 0xD5 };
#else
        /// What a patch point holds until it is patched: a five-byte nop.
        constexpr std::uint8_t NoOp[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
#endif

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

        /// Writes code over a patch point, as a hooking library would.
        ///
        /// @param point The patch point, in host code that is not writable.
        /// @param code The code written, at most PatchPointSize bytes.
        void Patch(void* point, std::span<const std::uint8_t> code)
        {
#ifdef _WIN32
            DWORD old = 0;
            BJIT_CHECK(VirtualProtect(point, code.size(), PAGE_EXECUTE_READWRITE, &old));
            std::memcpy(point, code.data(), code.size());
            VirtualProtect(point, code.size(), old, &old);
#else
            const auto page = static_cast<std::uintptr_t>(sysconf(_SC_PAGESIZE));
            const auto start = reinterpret_cast<std::uintptr_t>(point) & ~(page - 1);
            const auto length = reinterpret_cast<std::uintptr_t>(point) + code.size() - start;
            BJIT_CHECK(mprotect(reinterpret_cast<void*>(start), length, PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
            std::memcpy(point, code.data(), code.size());
            __builtin___clear_cache(static_cast<char*>(point), static_cast<char*>(point) + code.size());
            mprotect(reinterpret_cast<void*>(start), length, PROT_READ | PROT_EXEC);
#endif
        }

        const TestCase PatchPoint("A watched instruction's translation starts with a patch point", []
        {
            guest::Machine machine = LoadCode(Code);
            std::vector<void*> told;
            machine.WatchInstruction(Watched, [&](guest::Address address, void* point)
            {
                BJIT_CHECK(address == Watched);
                BJIT_CHECK(std::memcmp(point, NoOp, sizeof(NoOp)) == 0);
                told.push_back(point);
            });
            const auto stop = Run(machine);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 3);
            BJIT_CHECK(told.size() == 1);
            BJIT_CHECK(machine.GetPatchPoints(Watched) == told);
            BJIT_CHECK(machine.GetPatchPoints(Watched + 1).empty());
        });

        const TestCase Hook("Code written over a patch point sees and changes the guest's registers", []
        {
            guest::Machine machine = LoadCode(Code);
            machine.WatchInstruction(Watched, [](guest::Address, void* point)
            {
#if defined(__aarch64__)
                // add w0, w0, #10
                constexpr std::uint8_t AddTen[] = { 0x00, 0x28, 0x00, 0x11 };
#else
                // add eax, 10 occupies the five bytes of the patch point.
                constexpr std::uint8_t AddTen[] = { 0x05, 0x0A, 0x00, 0x00, 0x00 };
#endif
                Patch(point, AddTen);
            });
            const auto stop = Run(machine);
            BJIT_CHECK(stop && stop->Registers.EBX == 13);
        });

        const TestCase Rewatch("Watching a translated instruction translates it again", []
        {
            guest::Machine machine = LoadCode(Code);
            const auto before = Run(machine);
            BJIT_CHECK(before && before->Registers.EBX == 3);
            BJIT_CHECK(machine.GetPatchPoints(Watched).empty());
            int told = 0;
            machine.WatchInstruction(Watched, [&](guest::Address, void*)
            {
                told++;
            });
            const auto after = Run(machine);
            BJIT_CHECK(after && after->Registers.EBX == 3);
            BJIT_CHECK(told == 1);
            BJIT_CHECK(machine.GetPatchPoints(Watched).size() == 1);
        });
    }
}
