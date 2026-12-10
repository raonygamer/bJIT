#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/Recompiler.hpp>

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
        // Aligns a frame of 0x40 bytes to 16, for the body to write and load.
        constexpr std::uint8_t s_Prologue[] = {
            0x55,             // push ebp
            0x89, 0xE5,       // mov ebp, esp
            0x83, 0xEC, 0x40, // sub esp, 0x40
            0x83, 0xE4, 0xF0, // and esp, -16
        };

        // Returns XMM0's lanes in EAX, EBX, ECX and EDX.
        constexpr std::uint8_t s_Epilogue[] = {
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

        // Each lane from another source: memory written in halves, an immediate, a general
        // register and an XMM register, whose sources then change.
        constexpr std::uint8_t s_Lanes[] = {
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
        constexpr Address s_LanesLoad = SyntheticXBE::TextAddress + sizeof(s_Prologue) + sizeof(s_Lanes) - 5;

        // A fifth slot takes the first one's stash register; a slot written again keeps its.
        constexpr std::uint8_t s_Evicted[] = {
            0xC7, 0x44, 0x24, 0x10, 0xAA, 0xAA, 0xAA, 0xAA, // mov dword [esp+0x10], 0xaaaaaaaa
            0xC7, 0x44, 0x24, 0x14, 0x22, 0x22, 0x22, 0x22, // mov dword [esp+0x14], 0x22222222
            0xC7, 0x44, 0x24, 0x18, 0x33, 0x33, 0x33, 0x33, // mov dword [esp+0x18], 0x33333333
            0xC7, 0x44, 0x24, 0x1C, 0x44, 0x44, 0x44, 0x44, // mov dword [esp+0x1c], 0x44444444
            0xC7, 0x44, 0x24, 0x20, 0x55, 0x55, 0x55, 0x55, // mov dword [esp+0x20], 0x55555555
            0xC7, 0x44, 0x24, 0x14, 0xBB, 0xBB, 0xBB, 0xBB, // mov dword [esp+0x14], 0xbbbbbbbb
            0x0F, 0x10, 0x44, 0x24, 0x10,                   // movups xmm0, [esp+0x10]
        };

        // The slot is written again through another register.
        constexpr std::uint8_t s_Aliased[] = {
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0x8D, 0x5C, 0x24, 0x10,                         // lea ebx, [esp+0x10]
            0xC7, 0x03, 0x99, 0x99, 0x99, 0x99,             // mov dword [ebx], 0x99999999
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        // One byte of a stashed slot is written again.
        constexpr std::uint8_t s_Partial[] = {
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0xC7, 0x44, 0x24, 0x14, 0x22, 0x22, 0x22, 0x22, // mov dword [esp+0x14], 0x22222222
            0xC6, 0x44, 0x24, 0x11, 0x77,                   // mov byte [esp+0x11], 0x77
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        // A stashed slot straddles two lanes of the load.
        constexpr std::uint8_t s_Straddling[] = {
            0xC7, 0x44, 0x24, 0x10, 0x00, 0x00, 0x00, 0x00, // mov dword [esp+0x10], 0
            0xC7, 0x44, 0x24, 0x14, 0x00, 0x00, 0x00, 0x00, // mov dword [esp+0x14], 0
            0xC7, 0x44, 0x24, 0x18, 0x33, 0x33, 0x33, 0x33, // mov dword [esp+0x18], 0x33333333
            0xC7, 0x44, 0x24, 0x1C, 0x44, 0x44, 0x44, 0x44, // mov dword [esp+0x1c], 0x44444444
            0xC7, 0x44, 0x24, 0x12, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x12], 0x11111111
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        // ESP moves between the stores and the load.
        constexpr std::uint8_t s_Moved[] = {
            0xC7, 0x44, 0x24, 0x10, 0x11, 0x11, 0x11, 0x11, // mov dword [esp+0x10], 0x11111111
            0xC7, 0x44, 0x24, 0x14, 0x22, 0x22, 0x22, 0x22, // mov dword [esp+0x14], 0x22222222
            0x50,                                           // push eax
            0x58,                                           // pop eax
            0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
        };

        struct Lanes
        {
            std::uint32_t EAX;
            std::uint32_t EBX;
            std::uint32_t ECX;
            std::uint32_t EDX;
        };

        // Runs body between the prologue and the epilogue with blocks optimized as they are
        // translated, and checks how many loads were rebuilt.
        std::optional<Lanes> run(std::span<const std::uint8_t> body, std::uint64_t rebuiltLoads, std::optional<Address> watched = std::nullopt)
        {
            std::vector<std::uint8_t> code(std::begin(s_Prologue), std::end(s_Prologue));
            code.insert(code.end(), body.begin(), body.end());
            code.insert(code.end(), std::begin(s_Epilogue), std::end(s_Epilogue));

            const magnum::Mode mode = magnum::mode();
            magnum::setMode(magnum::Mode::AtTranslation);
            const magnum::Statistics before = magnum::statistics();
            std::optional<StopInfo> stop;
            {
                Recompiler recompiler;
                const auto loaded = recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(code)).value());
                BJIT_CHECK(loaded);
                if (watched)
                {
                    recompiler.watchInstruction(*watched, [](Address, void*)
                    {
                    });
                }
                if (loaded)
                {
                    auto result = tests::run(recompiler);
                    BJIT_CHECK(result);
                    if (result)
                    {
                        stop = *result;
                    }
                }
            }
            const magnum::Statistics after = magnum::statistics();
            magnum::setMode(mode);
            BJIT_CHECK(after.RebuiltLoads - before.RebuiltLoads == rebuiltLoads);
            if (!stop)
            {
                return std::nullopt;
            }
            BJIT_CHECK(stop->Reason == StopReason::ThreadExit);
            return Lanes{ stop->Registers.EAX, stop->Registers.EBX, stop->Registers.ECX, stop->Registers.EDX };
        }

        const ReencodingTestCase s_RebuildsLanes("Magnum builds a stack load from stashed stores and memory", []
        {
            const std::optional<Lanes> lanes = run(s_Lanes, 1);
            if (!lanes)
            {
                return;
            }
            BJIT_CHECK(lanes->EAX == 0x11111111);
            BJIT_CHECK(lanes->EBX == 0x22222222);
            BJIT_CHECK(lanes->ECX == 0x33333333);
            BJIT_CHECK(lanes->EDX == 0x44444444);
        });

        const ReencodingTestCase s_ReusesStashes("Magnum reuses stash registers as slots are evicted and written again", []
        {
            const std::optional<Lanes> lanes = run(s_Evicted, 1);
            if (!lanes)
            {
                return;
            }
            BJIT_CHECK(lanes->EAX == 0xAAAAAAAA);
            BJIT_CHECK(lanes->EBX == 0xBBBBBBBB);
            BJIT_CHECK(lanes->ECX == 0x33333333);
            BJIT_CHECK(lanes->EDX == 0x44444444);
        });

        const ReencodingTestCase s_ForgetsAliasedWrites("Magnum forgets its stashes when memory is written through another register", []
        {
            const std::optional<Lanes> lanes = run(s_Aliased, 0);
            BJIT_CHECK(lanes && lanes->EAX == 0x99999999);
        });

        const ReencodingTestCase s_ForgetsPartialWrites("Magnum loads a slot written in part from memory", []
        {
            const std::optional<Lanes> lanes = run(s_Partial, 1);
            BJIT_CHECK(lanes && lanes->EAX == 0x11117711 && lanes->EBX == 0x22222222);
        });

        const ReencodingTestCase s_KeepsStraddlingLoads("Magnum keeps a load that a stashed slot straddles", []
        {
            const std::optional<Lanes> lanes = run(s_Straddling, 0);
            if (!lanes)
            {
                return;
            }
            BJIT_CHECK(lanes->EAX == 0x11110000);
            BJIT_CHECK(lanes->EBX == 0x00001111);
            BJIT_CHECK(lanes->ECX == 0x33333333);
            BJIT_CHECK(lanes->EDX == 0x44444444);
        });

        const ReencodingTestCase s_ForgetsMovedStack("Magnum forgets its stashes when ESP moves", []
        {
            const std::optional<Lanes> lanes = run(s_Moved, 0);
            BJIT_CHECK(lanes && lanes->EAX == 0x11111111 && lanes->EBX == 0x22222222);
        });

        const ReencodingTestCase s_KeepsWatchedLoads("Magnum leaves a watched load as it is", []
        {
            const std::optional<Lanes> lanes = run(s_Lanes, 0, s_LanesLoad);
            BJIT_CHECK(lanes && lanes->EAX == 0x11111111 && lanes->EDX == 0x44444444);
        });
        const ReencodingTestCase s_OptimizesInBackground("Magnum optimizes a hot block in the background, in place of the one running", []
        {
            // Stores four lanes to the stack and loads them back as one, many times over,
            // which stays one block long enough for the optimizer to find it hot.
            constexpr std::uint32_t iterations = 0x03000000;
            constexpr std::uint8_t loop[] = {
                0xBE, 0x00, 0x00, 0x00, 0x03,                   // mov esi, iterations
                0x31, 0xFF,                                     // xor edi, edi
                0x89, 0x74, 0x24, 0x10,                         // loop: mov [esp+0x10], esi
                0xC7, 0x44, 0x24, 0x14, 0x01, 0x00, 0x00, 0x00, // mov dword [esp+0x14], 1
                0xC7, 0x44, 0x24, 0x18, 0x02, 0x00, 0x00, 0x00, // mov dword [esp+0x18], 2
                0xC7, 0x44, 0x24, 0x1C, 0x03, 0x00, 0x00, 0x00, // mov dword [esp+0x1c], 3
                0x0F, 0x28, 0x44, 0x24, 0x10,                   // movaps xmm0, [esp+0x10]
                0x66, 0x0F, 0x7E, 0xC0,                         // movd eax, xmm0
                0x01, 0xC7,                                     // add edi, eax
                0x4E,                                           // dec esi
                0x75, 0xD6,                                     // jnz loop
                0x89, 0xF8,                                     // mov eax, edi
                0xC9,                                           // leave
                0xC3,                                           // ret
            };
            constexpr Address loopAddress = SyntheticXBE::TextAddress + sizeof(s_Prologue) + 7;
            std::vector<std::uint8_t> code(std::begin(s_Prologue), std::end(s_Prologue));
            code.insert(code.end(), std::begin(loop), std::end(loop));

            std::mutex mutex;
            std::vector<std::string> lines;
            const magnum::Mode mode = magnum::mode();
            magnum::setMode(magnum::Mode::InBackground);
            const magnum::Statistics before = magnum::statistics();
            std::optional<StopInfo> stop;
            {
                Recompiler recompiler;
                const auto loaded = recompiler.loadXBE(XBEImage::parse(SyntheticXBE::build(code)).value());
                BJIT_CHECK(loaded);
                recompiler.setLog([&](LogCategory, std::string_view text)
                {
                    std::scoped_lock lock(mutex);
                    lines.emplace_back(text);
                }, static_cast<LogCategories>(LogCategory::Optimization));
                if (loaded)
                {
                    auto result = tests::run(recompiler);
                    BJIT_CHECK(result);
                    if (result)
                    {
                        stop = *result;
                    }
                }
            }
            const magnum::Statistics after = magnum::statistics();
            magnum::setMode(mode);
            BJIT_CHECK(after.ReoptimizedBlocks - before.ReoptimizedBlocks == 1);
            BJIT_CHECK(after.RebuiltLoads - before.RebuiltLoads == 1);
            BJIT_CHECK(stop && stop->Reason == StopReason::ThreadExit);
            // The sum of iterations down to 1, which the first translation and the optimized
            // one computed between them.
            constexpr std::uint64_t sum = std::uint64_t{ iterations } * (iterations + 1) / 2;
            BJIT_CHECK(stop && stop->Registers.EAX == static_cast<std::uint32_t>(sum));
            if ((builtLogCategories() & static_cast<LogCategories>(LogCategory::Optimization)) != 0)
            {
                const auto has = [&](std::string_view text)
                {
                    return std::ranges::any_of(lines, [&](const std::string& line)
                    {
                        return line.find(text) != std::string::npos;
                    });
                };
                const std::string address = std::format("0x{:08X}", loopAddress);
                BJIT_CHECK(has("queued " + address + ", entries"));
                BJIT_CHECK(has("retranslated " + address));
            }
        });
    }
}
