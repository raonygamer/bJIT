#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Machine.hpp>

#include <algorithm>
#include <cstdint>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// Aligns a frame of 0x40 bytes to 16, for the body to write and load.
        constexpr std::uint8_t Prologue[] = {
            0x55,             // push ebp
            0x89, 0xE5,       // mov ebp, esp
            0x83, 0xEC, 0x40, // sub esp, 0x40
            0x83, 0xE4, 0xF0, // and esp, -16
        };

        /// Returns XMM0's lanes in EAX, EBX, ECX and EDX.
        constexpr std::uint8_t Epilogue[] = {
            0x66, 0x0F, 0x7E, 0xC0,       // movd eax, xmm0
            0x66, 0x0F, 0x70, 0xD0, 0x55, // pshufd xmm2, xmm0, 0x55
            0x66, 0x0F, 0x7E, 0xD3,       // movd ebx, xmm2
            0x66, 0x0F, 0x70, 0xD0, 0xAA, // pshufd xmm2, xmm0, 0xaa
            0x66, 0x0F, 0x7E, 0xD1,       // movd ecx, xmm2
            0x66, 0x0F, 0x70, 0xD0, 0xFF, // pshufd xmm2, xmm0, 0xff
            0x66, 0x0F, 0x7E, 0xD2,       // movd edx, xmm2
            0xC9,                         // leave
            0xC3,                         // ret
        };

        /// Each lane from another source: memory written in halves, an immediate, a general
        /// register and an XMM register, whose sources then change.
        constexpr std::uint8_t MixedLanes[] = {
            0x66, 0xC7, 0x44, 0x24, 0x1C, 0x44, 0x44,       // mov word [esp+0x1c], 0x4444
            0x66, 0xC7, 0x44, 0x24, 0x1E, 0x44, 0x44,       // mov word [esp+0x1e], 0x4444
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0xB9, 0x22, 0x22, 0x22, 0x22,                   // mov ecx, 0x22222222
            0x89, 0x4C, 0x24, 0x14,                         // mov [esp+0x14], ecx
            0xB8, 0x33, 0x33, 0x33, 0x33,                   // mov eax, 0x33333333
            0x66, 0x0F, 0x6E, 0xC8,                         // movd xmm1, eax
            0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x18,             // movss [esp+0x18], xmm1
            0x31, 0xC9,                                     // xor ecx, ecx
            0x66, 0x0F, 0x6E, 0xC9,                         // movd xmm1, ecx
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };
        /// The address of MixedLanes' load, run between the prologue and the epilogue.
        constexpr guest::Address MixedLanesLoad = SyntheticXBE::TextAddress + sizeof(Prologue) + sizeof(MixedLanes) - 5;

        /// A fifth slot takes the first one's stash register; a slot written again keeps its.
        constexpr std::uint8_t Evicted[] = {
            0xC7, 0x44, 0x24, 0x10, 0xAA, 0xAA, 0xAA, 0xAA, // mov dword [esp+0x10], 0xaaaaaaaa
            0xC7, 0x44, 0x24, 0x14, 0x22, 0x22, 0x22, 0x22, // mov dword [esp+0x14], 0x22222222
            0xC7, 0x44, 0x24, 0x18, 0x33, 0x33, 0x33, 0x33, // mov dword [esp+0x18], 0x33333333
            0xC7, 0x44, 0x24, 0x1C, 0x44, 0x44, 0x44, 0x44, // mov dword [esp+0x1c], 0x44444444
            0xC7, 0x44, 0x24, 0x20, 0x55, 0x55, 0x55, 0x55, // mov dword [esp+0x20], 0x55555555
            0xC7, 0x44, 0x24, 0x14, 0xBB, 0xBB, 0xBB, 0xBB, // mov dword [esp+0x14], 0xbbbbbbbb
            0x0F, 0x10, 0x44, 0x24, 0x10,                   // movups xmm0, [esp+0x10]
        };

        /// The slot is written again through another register.
        constexpr std::uint8_t Aliased[] = {
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0x8D, 0x5C, 0x24, 0x10,                         // lea ebx, [esp+0x10]
            0xC7, 0x03, 0x99, 0x99, 0x99, 0x99,             // mov dword [ebx], 0x99999999
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        /// One byte of a stashed slot is written again.
        constexpr std::uint8_t Partial[] = {
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0xC7, 0x44, 0x24, 0x14, 0x22, 0x22, 0x22, 0x22, // mov dword [esp+0x14], 0x22222222
            0xC6, 0x44, 0x24, 0x11, 0x77,                   // mov byte [esp+0x11], 0x77
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        /// A stashed slot straddles two lanes of the load.
        constexpr std::uint8_t Straddling[] = {
            0xC7, 0x44, 0x24, 0x10, 0x00, 0x00, 0x00, 0x00, // mov dword [esp+0x10], 0
            0xC7, 0x44, 0x24, 0x14, 0x00, 0x00, 0x00, 0x00, // mov dword [esp+0x14], 0
            0xC7, 0x44, 0x24, 0x18, 0x33, 0x33, 0x33, 0x33, // mov dword [esp+0x18], 0x33333333
            0xC7, 0x44, 0x24, 0x1C, 0x44, 0x44, 0x44, 0x44, // mov dword [esp+0x1c], 0x44444444
            0xC7, 0x44, 0x24, 0x12, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x12], 0x11111111
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        /// ESP moves between the stores and the load.
        constexpr std::uint8_t Moved[] = {
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0xC7, 0x44, 0x24, 0x14, 0x22, 0x22, 0x22, 0x22, // mov dword [esp+0x14], 0x22222222
            0x50,                                           // push eax
            0x58,                                           // pop eax
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        /// Pushes, a direct call and pops in a row, whose moves of ESP Magnum T2 merges. The
        /// callee reads its arguments; EBP ends as how far ESP is from where it began.
        constexpr std::uint8_t StackRun[] = {
            0x89, 0xE5,                   // mov ebp, esp
            0xB8, 0x33, 0x33, 0x33, 0x33, // mov eax, 0x33333333
            0xBB, 0x44, 0x44, 0x44, 0x44, // mov ebx, 0x44444444
            0x68, 0x11, 0x11, 0x11, 0x11, // push 0x11111111
            0x68, 0x22, 0x22, 0x22, 0x22, // push 0x22222222
            0x50,                         // push eax
            0x53,                         // push ebx
            0xE8, 0x07, 0x00, 0x00, 0x00, // call callee
            0x5A,                         // pop edx
            0x5E,                         // pop esi
            0x5F,                         // pop edi
            0x5B,                         // pop ebx
            0x29, 0xE5,                   // sub ebp, esp
            0xC3,                         // ret
            0x8B, 0x44, 0x24, 0x04,       // callee: mov eax, [esp+4]
            0x8B, 0x4C, 0x24, 0x10,       //         mov ecx, [esp+0x10]
            0xC3,                         //         ret
        };
        /// The address of StackRun's push eax, in the middle of the run.
        constexpr guest::Address StackRunPushEAX = SyntheticXBE::TextAddress + 22;

        /// Runs StackRun optimized, with an instruction watched where given, checks how many
        /// moves of ESP were merged, and checks the registers it ends with.
        ///
        /// @param watched The instruction watched, if any.
        /// @param mergedStackMoves How many moves of ESP Magnum T2 should merge.
        void RunStackRun(std::optional<guest::Address> watched, std::uint64_t mergedStackMoves)
        {
            const magnum::Mode mode = magnum::GetMode();
            magnum::SetMode(magnum::Mode::AtTranslation);
            const magnum::Statistics before = magnum::GetStatistics();
            std::optional<guest::StopInfo> stop;
            {
                guest::Machine machine;
                const auto loaded = machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(StackRun)).value());
                BJIT_CHECK(loaded);
                if (watched)
                {
                    machine.WatchInstruction(*watched, [](guest::Address, void*)
                    {
                    });
                }
                if (loaded)
                {
                    auto result = machine.Run();
                    BJIT_CHECK(result);
                    if (result)
                    {
                        stop = *result;
                    }
                }
            }
            const magnum::Statistics after = magnum::GetStatistics();
            magnum::SetMode(mode);
            BJIT_CHECK(after.MergedStackMoves - before.MergedStackMoves == mergedStackMoves);
            BJIT_CHECK(stop && stop->Reason == guest::StopReason::ThreadExit);
            if (!stop)
            {
                return;
            }
            const guest::RegisterState& registers = stop->Registers;
            BJIT_CHECK(registers.EAX == 0x44444444 && registers.ECX == 0x11111111);
            BJIT_CHECK(registers.EDX == 0x44444444 && registers.ESI == 0x33333333 && registers.EDI == 0x22222222 && registers.EBX == 0x11111111);
            BJIT_CHECK(registers.EBP == 0);
        }

        /// XMM0's lanes, as the epilogue returns them.
        struct Lanes
        {
            std::uint32_t EAX; ///< The lowest lane.
            std::uint32_t EBX; ///< The second lane.
            std::uint32_t ECX; ///< The third lane.
            std::uint32_t EDX; ///< The highest lane.
        };

        /// Runs @p body between the prologue and the epilogue with blocks optimized as they are
        /// translated, and checks how many loads were rebuilt.
        ///
        /// @param body The machine code run, which leaves its result in XMM0.
        /// @param rebuiltLoads How many loads Magnum should rebuild from stashed stores.
        /// @param watched The instruction watched, if any.
        /// @return XMM0's lanes at the end, or nothing where the run failed.
        std::optional<Lanes> Run(std::span<const std::uint8_t> body, std::uint64_t rebuiltLoads, std::optional<guest::Address> watched = std::nullopt)
        {
            std::vector<std::uint8_t> code(std::begin(Prologue), std::end(Prologue));
            code.insert(code.end(), body.begin(), body.end());
            code.insert(code.end(), std::begin(Epilogue), std::end(Epilogue));

            const magnum::Mode mode = magnum::GetMode();
            magnum::SetMode(magnum::Mode::AtTranslation);
            const magnum::Statistics before = magnum::GetStatistics();
            std::optional<guest::StopInfo> stop;
            {
                guest::Machine machine;
                const auto loaded = machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(code)).value());
                BJIT_CHECK(loaded);
                if (watched)
                {
                    machine.WatchInstruction(*watched, [](guest::Address, void*)
                    {
                    });
                }
                if (loaded)
                {
                    auto result = machine.Run();
                    BJIT_CHECK(result);
                    if (result)
                    {
                        stop = *result;
                    }
                }
            }
            const magnum::Statistics after = magnum::GetStatistics();
            magnum::SetMode(mode);
            BJIT_CHECK(after.RebuiltLoads - before.RebuiltLoads == rebuiltLoads);
            if (!stop)
            {
                return std::nullopt;
            }
            BJIT_CHECK(stop->Reason == guest::StopReason::ThreadExit);
            return Lanes{ stop->Registers.EAX, stop->Registers.EBX, stop->Registers.ECX, stop->Registers.EDX };
        }

        const TestCase TranslationSteps("Inspection keeps both tiers and the translated stack run after the mode changes", []
        {
            constexpr std::uint8_t Code[] = {
                0x8B, 0x44, 0x24, 4,       // mov eax, [esp + 4]
                0x25, 0xFF, 0, 0, 0,       // and eax, 255
                0x50, 0x51, 0x59, 0x58,    // push eax, push ecx, pop ecx, pop eax
                0xC3,                      // ret
            };
            const auto previous = magnum::GetMode();
            magnum::SetMode(magnum::Mode::AtTranslation);
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            constexpr auto Entry = SyntheticXBE::TextAddress;
            BJIT_CHECK(machine.EmitBlock(Entry));
            magnum::SetMode(magnum::Mode::Off);
            const auto before = magnum::GetStatistics();
            guest::TranslationView plain = {};
            const auto view = machine.InspectTranslation(Entry, false, &plain);
            magnum::SetMode(previous);
            BJIT_CHECK(plain.Host == view->Host && plain.T1 && !plain.T2);
            BJIT_CHECK(plain.Code != view->Code && plain.Instructions.size() == view->Instructions.size());
            BJIT_CHECK(plain.Changes.empty());
            BJIT_CHECK(magnum::GetStatistics().MergedStackMoves == before.MergedStackMoves);
            BJIT_CHECK(magnum::GetStatistics().T1Changes == before.T1Changes);
            BJIT_CHECK(machine.InspectTranslation(Entry)->Code == view->Code);
            BJIT_CHECK(!machine.InspectTranslation(0, false, &plain) && plain.Code.empty());
            BJIT_CHECK(view && view->T1 && view->T2 && !view->Debug);
            BJIT_CHECK(view->Changes.size() == 2);
            BJIT_CHECK(view->Changes.front().Stage == guest::TranslationStage::T1);
            BJIT_CHECK(view->Changes.front().Detail.starts_with("movzx"));
            BJIT_CHECK(view->Changes.back().Stage == guest::TranslationStage::StackMerge);
            BJIT_CHECK(view->Changes.back().First == Entry + 9 && view->Changes.back().Last == Entry + 12);
        });

        const TestCase ConvertedLanes("Scalar conversions keep the stored bits, live low lane and untouched high lanes", []
        {
            constexpr std::uint8_t Code[] = {
                0x66, 0x0F, 0x76, 0xC9,             // pcmpeqd xmm1, xmm1
                0xB8, 0xFE, 0xFF, 0xFF, 0xFF,       // mov eax, -2
                0xF3, 0x0F, 0x2A, 0xC8,             // cvtsi2ss xmm1, eax
                0xB8, 0x03, 0x00, 0x00, 0x00,       // mov eax, 3
                0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10, // movss [esp+0x10], xmm1
                0xF3, 0x0F, 0x2A, 0xC8,             // cvtsi2ss xmm1, eax
                0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x14, // movss [esp+0x14], xmm1
                0xF3, 0x0F, 0x10, 0xC9,             // movss xmm1, xmm1
                0x0F, 0x28, 0x44, 0x24, 0x10,       // movaps xmm0, [esp+0x10]
                0x0F, 0x16, 0xC1,                   // movlhps xmm0, xmm1
            };
            const auto lanes = Run(Code, 1);
            BJIT_CHECK(lanes && lanes->EAX == 0xC0000000 && lanes->EBX == 0x40400000);
            BJIT_CHECK(lanes && lanes->ECX == 0x40400000 && lanes->EDX == 0xFFFFFFFF);
        });

        const TestCase ConvertedReload("A converted lane is visible through an alias when the next load replaces it", []
        {
            constexpr std::uint8_t Code[] = {
                0x8D, 0x54, 0x24, 0x10,             // lea edx, [esp+0x10]
                0xB8, 0x07, 0x00, 0x00, 0x00,       // mov eax, 7
                0xF3, 0x0F, 0x2A, 0xC8,             // cvtsi2ss xmm1, eax
                0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10, // movss [esp+0x10], xmm1
                0xF3, 0x0F, 0x10, 0x0A,             // movss xmm1, [edx]
                0x0F, 0x28, 0x44, 0x24, 0x10,       // movaps xmm0, [esp+0x10]
                0x0F, 0x16, 0xC1,                   // movlhps xmm0, xmm1
            };
            const auto lanes = Run(Code, 1);
            BJIT_CHECK(lanes && lanes->EAX == 0x40E00000 && lanes->ECX == lanes->EAX && lanes->EDX == 0);
            constexpr guest::Address Reload = SyntheticXBE::TextAddress + sizeof(Prologue) + 19;
            const auto watched = Run(Code, 0, Reload);
            BJIT_CHECK(watched && watched->EAX == 0x40E00000 && watched->ECX == watched->EAX);
        });

        const TestCase ReusesVector("Magnum retains the aligned store and reuses only an unchanged register and slot", []
        {
            constexpr std::uint8_t Code[] = {
                0x66, 0x0F, 0x76, 0xC0,       // pcmpeqd xmm0, xmm0
                0x0F, 0x29, 0x44, 0x24, 0x10, // movaps [esp+16], xmm0
                0x8B, 0x44, 0x24, 0x10,       // mov eax, [esp+16]
                0x0F, 0x28, 0x44, 0x24, 0x10, // movaps xmm0, [esp+16]
                0x66, 0x0F, 0x6E, 0xC8,       // movd xmm1, eax
                0x0F, 0x16, 0xC1,             // movlhps xmm0, xmm1
            };
            const auto lanes = Run(Code, 1);
            BJIT_CHECK(lanes && lanes->EAX == 0xFFFFFFFF && lanes->ECX == lanes->EAX && lanes->EDX == 0);
            for (const auto offset : { 4, 9, 13 })
            {
                const auto watched = Run(Code, 0, SyntheticXBE::TextAddress + sizeof(Prologue) + offset);
                BJIT_CHECK(watched && watched->EAX == 0xFFFFFFFF && watched->ECX == watched->EAX);
            }

            constexpr std::uint8_t Changed[] = {
                0x66, 0x0F, 0x76, 0xC0,       // pcmpeqd xmm0, xmm0
                0x0F, 0x29, 0x44, 0x24, 0x10, // movaps [esp+16], xmm0
                0x0F, 0x57, 0xC0,             // xorps xmm0, xmm0
                0x0F, 0x28, 0x44, 0x24, 0x10, // movaps xmm0, [esp+16]
                0x0F, 0x29, 0x44, 0x24, 0x20, // movaps [esp+32], xmm0
                0x0F, 0x28, 0x4C, 0x24, 0x20, // movaps xmm1, [esp+32]
                0x0F, 0x29, 0x4C, 0x24, 0x10, // movaps [esp+16], xmm1
                0x0F, 0x28, 0x4C, 0x24, 0x20, // movaps xmm1, [esp+32]
                0x0F, 0x29, 0x44, 0x24, 0x10, // movaps [esp+16], xmm0
                0x8D, 0x44, 0x24, 0x10,       // lea eax, [esp+16]
                0xC7, 0x00, 0x42, 0, 0, 0,    // mov dword [eax], 0x42
                0x0F, 0x28, 0x44, 0x24, 0x10, // movaps xmm0, [esp+16]
            };
            const auto changed = Run(Changed, 0);
            BJIT_CHECK(changed && changed->EAX == 0x42 && changed->EDX == 0xFFFFFFFF);
        });

        const TestCase UpdatedVector("A scalar result refreshes only the matching lane of a stored vector", []
        {
            std::uint8_t code[] = {
                0xB8, 0, 0, 0x80, 0x40,             // mov eax, 4.0f
                0x66, 0x0F, 0x6E, 0xC0,             // movd xmm0, eax
                0x0F, 0xC6, 0xC0, 0x00,             // shufps xmm0, xmm0, 0
                0x0F, 0x29, 0x44, 0x24, 0x10,       // movaps [esp+16], xmm0
                0xF3, 0x0F, 0x51, 0xC0,             // sqrtss xmm0, xmm0
                0x8D, 0x4C, 0x24, 0x18,             // lea ecx, [esp+24]
                0xF3, 0x0F, 0x11, 0x44, 0x24, 0x10, // movss [esp+16], xmm0
                0x0F, 0x28, 0x44, 0x24, 0x10,       // movaps xmm0, [esp+16]
            };
            const auto lanes = Run(code, 1);
            BJIT_CHECK(lanes && lanes->EAX == 0x40000000 && lanes->EBX == 0x40800000);
            BJIT_CHECK(lanes && lanes->ECX == lanes->EBX && lanes->EDX == lanes->EBX);
            const auto watched = Run(code, 0, SyntheticXBE::TextAddress + sizeof(Prologue) + 26);
            BJIT_CHECK(watched && watched->EAX == 0x40000000 && watched->EBX == 0x40800000);
            code[sizeof(code) - 6] = 0x14; // movss [esp+20], xmm0
            const auto other = Run(code, 1);
            BJIT_CHECK(other && other->EAX == 0x40800000 && other->EBX == 0x40000000);
        });

        const TestCase RebuildsLanes("Magnum builds a stack load from stashed stores and memory", []
        {
            const std::optional<Lanes> lanes = Run(MixedLanes, 1);
            if (!lanes)
            {
                return;
            }
            BJIT_CHECK(lanes->EAX == 0x11111111);
            BJIT_CHECK(lanes->EBX == 0x22222222);
            BJIT_CHECK(lanes->ECX == 0x33333333);
            BJIT_CHECK(lanes->EDX == 0x44444444);
        });

        const TestCase ReusesStashes("Magnum reuses stash registers as slots are evicted and written again", []
        {
            const std::optional<Lanes> lanes = Run(Evicted, 1);
            if (!lanes)
            {
                return;
            }
            BJIT_CHECK(lanes->EAX == 0xAAAAAAAA);
            BJIT_CHECK(lanes->EBX == 0xBBBBBBBB);
            BJIT_CHECK(lanes->ECX == 0x33333333);
            BJIT_CHECK(lanes->EDX == 0x44444444);
        });

        const TestCase ForgetsAliasedWrites("Magnum forgets its stashes when memory is written through another register", []
        {
            const std::optional<Lanes> lanes = Run(Aliased, 0);
            BJIT_CHECK(lanes && lanes->EAX == 0x99999999);
        });

        const TestCase ForgetsPartialWrites("Magnum loads a slot written in part from memory", []
        {
            const std::optional<Lanes> lanes = Run(Partial, 1);
            BJIT_CHECK(lanes && lanes->EAX == 0x11117711 && lanes->EBX == 0x22222222);
        });

        const TestCase KeepsStraddlingLoads("Magnum keeps a load that a stashed slot straddles", []
        {
            const std::optional<Lanes> lanes = Run(Straddling, 0);
            if (!lanes)
            {
                return;
            }
            BJIT_CHECK(lanes->EAX == 0x11110000);
            BJIT_CHECK(lanes->EBX == 0x00001111);
            BJIT_CHECK(lanes->ECX == 0x33333333);
            BJIT_CHECK(lanes->EDX == 0x44444444);
        });

        const TestCase ForgetsMovedStack("Magnum forgets its stashes when ESP moves", []
        {
            const std::optional<Lanes> lanes = Run(Moved, 0);
            BJIT_CHECK(lanes && lanes->EAX == 0x11111111 && lanes->EBX == 0x22222222);
        });

        const TestCase KeepsWatchedLoads("Magnum leaves a watched load as it is", []
        {
            const std::optional<Lanes> lanes = Run(MixedLanes, 0, MixedLanesLoad);
            BJIT_CHECK(lanes && lanes->EAX == 0x11111111 && lanes->EDX == 0x44444444);
        });

        const TestCase MergesStackMoves("Magnum moves ESP once for pushes, a call and pops in a row", []
        {
            // Four pushes and the call's move into one, and four pops into one. The first
            // return comes back through the dispatcher, which translates the pops again as a
            // block of their own: three more.
            RunStackRun(std::nullopt, 10);
        });

        const TestCase Stages("Magnum stages select the next translation independently", []
        {
            constexpr std::uint8_t Code[] = {
                0x68, 0x34, 0x12, 0x78, 0x56, // push 0x56781234
                0x51,                         // push ecx
                0x8B, 0x44, 0x24, 0x04,       // mov eax, [esp+4]
                0x25, 0xFF, 0xFF, 0x00, 0x00, // and eax, 0xffff
                0x59, 0x5A,                   // pop ecx; pop edx
                0xC3,                         // ret
            };
            const auto saved = magnum::GetMode();
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            for (const auto mode : { magnum::Mode::Off, magnum::Mode::T1Only, magnum::Mode::T2Only, magnum::Mode::AtTranslation })
            {
                magnum::SetMode(mode);
                machine.Retranslate(SyntheticXBE::TextAddress, 1);
                const auto before = magnum::GetStatistics();
                const auto result = machine.Run();
                const auto after = magnum::GetStatistics();
                BJIT_CHECK(result && result->Registers.EAX == 0x1234 && result->Registers.EDX == 0x56781234);
                BJIT_CHECK((after.T1Changes != before.T1Changes) == magnum::UsesT1(mode));
                BJIT_CHECK((after.MergedStackMoves != before.MergedStackMoves) == magnum::UsesT2(mode));
            }
            magnum::SetMode(saved);
        });

        const TestCase PairedStackRegisters("Register stack pairs keep word order, overwritten destinations and the return slot", []
        {
            constexpr std::uint8_t Code[] = {
                0xB8, 0x56, 0x34, 0x12, 0x00, // mov eax,0x123456
                0xB9, 0xCD, 0xAB, 0x00, 0x00, // mov ecx,0xabcd
                0x50, 0x51, 0x50, 0x50,       // push eax, ecx, eax, eax
                0x5A, 0x5B, 0x5E, 0x5E,       // pop edx, ebx, esi, esi
                0x51, 0x50, 0x53,             // save three words
                0x59, 0x58, 0x5F,             // last pop is adjacent to ret
                0xC3,
            };
            const auto saved = magnum::GetMode();
            guest::Machine machine;
            BJIT_CHECK(machine.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
            for (const auto mode : { magnum::Mode::Off, magnum::Mode::T2Only, magnum::Mode::AtTranslation })
            {
                magnum::SetMode(mode);
                machine.Retranslate(SyntheticXBE::TextAddress, 1);
                const auto result = machine.Run();
                BJIT_CHECK(result && result->Reason == guest::StopReason::ThreadExit);
                if (result)
                {
                    const auto& registers = result->Registers;
                    BJIT_CHECK(registers.EAX == 0x123456 && registers.EBX == 0x123456 && registers.ECX == 0x123456);
                    BJIT_CHECK(registers.EDX == 0x123456 && registers.ESI == 0x123456 && registers.EDI == 0xABCD);
                }
            }
            magnum::SetMode(saved);
        });

        const TestCase SplitsWatchedStackRuns("Magnum moves ESP before a watched push", []
        {
            // The watch sees ESP where the guest has it: two pushes, then two and the call, and
            // the pops as without the watch.
            RunStackRun(StackRunPushEAX, 9);
        });
    }
}
