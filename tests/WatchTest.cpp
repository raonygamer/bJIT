#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Recompiler.hpp>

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
        constexpr std::uint8_t s_Code[] = {
            0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
            0x83, 0xC0, 0x02,             // add eax, 2 (watched)
            0x89, 0xC3,                   // mov ebx, eax
            0xC3,                         // ret
        };
        constexpr Address s_Watched = SyntheticXBE::TextAddress + 5;
        constexpr std::uint8_t s_NoOp[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };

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

        // Writes code over a patch point, as a hooking library would.
        void patch(void* point, std::span<const std::uint8_t> code)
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
            mprotect(reinterpret_cast<void*>(start), length, PROT_READ | PROT_EXEC);
#endif
        }

        const TranslationTestCase s_PatchPoint("A watched instruction's translation starts with a patch point", []
        {
            Recompiler recompiler = loadCode(s_Code);
            std::vector<void*> told;
            recompiler.watchInstruction(s_Watched, [&](Address address, void* point)
            {
                BJIT_CHECK(address == s_Watched);
                BJIT_CHECK(std::memcmp(point, s_NoOp, sizeof(s_NoOp)) == 0);
                told.push_back(point);
            });
            const auto stop = run(recompiler);
            if (!stop)
            {
                return;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            BJIT_CHECK(stop->Registers.EBX == 3);
            BJIT_CHECK(told.size() == 1);
            BJIT_CHECK(recompiler.patchPointsOf(s_Watched) == told);
            BJIT_CHECK(recompiler.patchPointsOf(s_Watched + 1).empty());
        });

        const TranslationTestCase s_PatchPointChecked("A watched instruction's patch point is where it is in a block whose entry checks the x87's state", []
        {
            // FNSTSW reads the x87's stack top, which a lowered block assumes and checks
            // as it is entered, ahead of its code.
            static constexpr std::uint8_t code[] = {
                0xDF, 0xE0,                   // fnstsw ax
                0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
                0x83, 0xC0, 0x02,             // add eax, 2 (watched)
                0x89, 0xC3,                   // mov ebx, eax
                0xC3,                         // ret
            };
            constexpr Address watched = SyntheticXBE::TextAddress + 7;
            Recompiler recompiler = loadCode(code);
            static constexpr std::uint8_t hook[] = { 0x05, 0x0A, 0x00, 0x00, 0x00 };
            int told = 0;
            recompiler.watchInstruction(watched, [&](Address, void* point)
            {
                BJIT_CHECK(std::memcmp(point, s_NoOp, sizeof(s_NoOp)) == 0);
                patch(point, hook);
                told++;
            });
            const auto stop = run(recompiler);
            BJIT_CHECK(told == 1);
            BJIT_CHECK(stop && stop->Registers.EBX == 13);
        });

        const TranslationTestCase s_Hook("Code written over a patch point sees and changes the guest's registers", []
        {
            Recompiler recompiler = loadCode(s_Code);
            // add eax, 10: five bytes, the patch point's size.
            static constexpr std::uint8_t hook[] = { 0x05, 0x0A, 0x00, 0x00, 0x00 };
            recompiler.watchInstruction(s_Watched, [&](Address, void* point)
            {
                patch(point, hook);
            });
            const auto stop = run(recompiler);
            BJIT_CHECK(stop && stop->Registers.EBX == 13);
        });

        const TranslationTestCase s_Rewatch("Watching a translated instruction translates it again", []
        {
            Recompiler recompiler = loadCode(s_Code);
            const auto before = run(recompiler);
            BJIT_CHECK(before && before->Registers.EBX == 3);
            BJIT_CHECK(recompiler.patchPointsOf(s_Watched).empty());
            int told = 0;
            recompiler.watchInstruction(s_Watched, [&](Address, void*)
            {
                told++;
            });
            const auto after = run(recompiler);
            BJIT_CHECK(after && after->Registers.EBX == 3);
            BJIT_CHECK(told == 1);
            BJIT_CHECK(recompiler.patchPointsOf(s_Watched).size() == 1);
        });
    }
}
