#include "BenchmarkImage.hpp"
#include "CodeGenerator.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Execution.hpp>
#include <bjit/guest/Machine.hpp>
#include <bjit/hook/Manager.hpp>
#include <bjit/translate/Rule.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>

/// A synthetic benchmark of bJIT: micro kernels, each one pattern of guest code, and a macro
/// program of tens of thousands of random functions, megabytes of code over 16 MB of data,
/// to measure translation and code that misses the caches. Each kernel runs once cold, with
/// its translation, then warm; results are checked against references where they are known.
namespace bjit::benchmarks
{
    namespace
    {
        /// The clock runs are timed by, which never goes back.
        using Clock = std::chrono::steady_clock;

        /// What the command line asks for.
        struct Options
        {
            std::uint32_t Functions = 24000; ///< The macro program's functions.
            std::uint32_t Seed = 1;          ///< The seed the code is generated from.
            double Scale = 1.0;              ///< What the micro kernels' iterations are multiplied by.
            std::uint32_t Passes = 5;        ///< The macro program's passes in each warm run.
            std::uint32_t Repeats = 3;       ///< The warm runs of each, of which the fastest counts.
            /// Runs only the micro kernels whose names contain it, and no macro program,
            /// where not empty.
            std::string Only;
            /// Where translations are dumped, where not empty; see SetTranslationDump.
            std::filesystem::path Dump;
            /// How many threads translate ahead of the guest, where set; see
            /// SetTranslationWorkers.
            std::optional<std::uint32_t> Workers;
        };

        /// A micro kernel to run.
        struct Micro
        {
            std::string_view Name;           ///< The name printed and matched by --only.
            guest::Address Program::* Entry; ///< The kernel's entry in the program.
            std::uint32_t Iterations;        ///< The iterations of a warm run.
            /// The checksum of a run of n iterations, or null where none is known.
            std::function<std::uint32_t(std::uint32_t)> Reference;
        };

        /// Steps the linear congruential generator the kernels use, with the constants of
        /// Numerical Recipes.
        ///
        /// @param value The generator's state.
        /// @return The next state.
        std::uint32_t LCG(std::uint32_t value)
        {
            return value * 1664525u + 1013904223u;
        }

        /// A kernel's EBX after n iterations of step, which sees ECX counting down from n.
        ///
        /// @param step One iteration, on the registers the kernel starts with: EAX 1, EDI 12345,
        ///             and ESI and EBX 0.
        /// @return The reference, which takes n.
        std::function<std::uint32_t(std::uint32_t)> Folding(std::function<void(std::uint32_t& ebx, std::uint32_t& eax, std::uint32_t& edi, std::uint32_t& esi, std::uint32_t ecx)> step)
        {
            return [step = std::move(step)](std::uint32_t n)
            {
                std::uint32_t eax = 1, ebx = 0, edi = 12345, esi = 0;
                for (std::uint32_t ecx = n; ecx != 0; ecx--)
                {
                    step(ebx, eax, edi, esi, ecx);
                }
                return ebx;
            };
        }

        /// Mix two constants that need both halves of a register.
        const auto MixConstants = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
        {
            ebx = (ebx + 0x3456789a) ^ 0x12345678;
        });

        /// Sum the loop counts whose low three bits are zero.
        const auto EqualZero = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
        {
            if (!(ecx & 7))
                ebx += ecx;
        });

        /// The reference of the kernels that call a function adding one to EBX in EAX.
        const auto CallOne = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
        {
            ebx += ebx + 1;
        });

        /// The string copy and fill kernels sum their data offsets.
        const auto CopyOffset = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
        {
            ebx += (ecx & 1023) << 8;
        });

        /// Lane three holds the previous accumulator in either stack layout.
        const auto RebuildVector = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
        {
            ebx += ebx + ecx;
        });

        /// Each scalar return feeds the next iteration to expose transfer latency.
        const auto DoubleScalar = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
        {
            ebx += ((ebx & 1023) + 1) * 2;
        });

        /// The reference for SSE bounds checks in both instruction orders.
        const auto Bounds = Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
        {
            const auto inside = [](unsigned value)
            {
                return value >= 32 && value <= 991;
            };
            const unsigned x = ecx & 1023;
            if (inside(x) && inside(x ^ 341) && inside(x ^ 682))
                ebx += ecx;
        });

        /// @param chain Feed the previous sum back into the next integer.
        /// @return Reference for signed stack conversions to single precision.
        auto IntegerSpill(bool chain)
        {
            return Folding([chain](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto input = chain ? ecx ^ ebx : ecx;
                const auto value = static_cast<std::int32_t>(input & 65535) - 32768;
                ebx += std::bit_cast<std::uint32_t>(static_cast<float>(value));
            });
        }

        /// @param iterations Number of times the count-up loop runs.
        /// @return The sum of the integers from zero through 31 per iteration.
        std::uint32_t CountSum(std::uint32_t iterations)
        {
            return iterations * (31u * 32 / 2);
        }

        /// Lists the micro kernels in the order they run.
        ///
        /// @param scale What each kernel's iterations are multiplied by, with at least one
        ///              left.
        /// @return The kernels.
        std::vector<Micro> Micros(double scale)
        {
            const auto n = [scale](double base)
            {
                return static_cast<std::uint32_t>(std::max(1.0, base * scale));
            };
            return {
                { "alu chain", &Program::ALU, n(200e6), Folding([](std::uint32_t& ebx, std::uint32_t& eax, std::uint32_t&, std::uint32_t&, std::uint32_t)
            {
                eax = LCG(eax);
                eax ^= eax >> 13;
                ebx += eax;
            }) },
                { "memory sequential", &Program::MemorySequential, n(200e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t& esi, std::uint32_t)
            {
                ebx += esi;
                esi = (esi + 1) & ((1u << 20) - 1);
            }) },
                { "memory globals", &Program::Globals, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "memory counter", &Program::MemoryCounter, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx - 1;
                if (ecx == 1)
                    ebx += ecx;
            }) },
                { "offset fields", &Program::FieldOffsets, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto field = ecx + 0x31abc;
                const auto base = field - 0x29000;
                ebx = ((ebx + field) ^ base) + base + 0x24304;
            }) },
                { "offset tables", &Program::TableOffsets, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto entry = (ecx & 7) * 3 + 1;
                ebx = (ebx + entry) ^ (entry + 24);
            }) },
                { "offset address", &Program::TableAddress, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto index = (ecx & 7) + 1;
                ebx = (ebx + index * 3 + 1) ^ (index * 4);
            }) },
                { "memory random 16 MB", &Program::MemoryRandom, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t)
            {
                edi = LCG(edi);
                ebx += (edi >> 10) & (BenchmarkImage::DataSize / 8 - 1);
            }) },
                { "short counter", &Program::ShortCounter, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto count = (ecx - 1) & 0xffff;
                ebx += count ? count : ecx;
            }) },
                { "byte counter", &Program::ByteCounter, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto overflow = (ebx & 255) == 127;
                const auto next = (ebx & ~255u) | ((ebx + 1) & 255);
                ebx = (next ^ overflow) + ecx;
            }) },
                { "compare equal", &Program::EqualBytes, n(40e6), std::identity{} },
                { "compare different", &Program::DifferentBytes, n(40e6), [](std::uint32_t iterations)
            {
                return iterations * 10;
            } },
                { "byte compare", &Program::ByteCompare, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx & 15) < 5 ? 16 : 0;
                ebx += (ebx & 15) < ((ecx >> 8) & 15) ? 16 : 0;
                ebx ^= ecx;
            }) },
                { "clear select", &Program::ClearSelect, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ebx < ecx;
                ebx ^= (ecx >> 2) & 1;
                ebx += ecx;
            }) },
                { "sse axis rotations", &Program::ShuffleAxes, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ebx ^ ecx;
                ebx = (ebx + value) ^ value;
            }) },
                { "join select", &Program::JoinSelect, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 2)
                    ebx = ecx;
                if (ebx > ecx)
                    ebx = 123;
                ebx += ecx;
            }) },
                { "guard load", &Program::GuardLoad, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t& eax, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 4)
                    eax = ecx;
                ebx += eax;
            }) },
                { "guard store", &Program::GuardStore, n(20e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 1)
                    ebx += 0x3f800000;
            }) },
                { "x87 unsigned", &Program::UnsignedFloat, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += std::bit_cast<std::uint32_t>(static_cast<float>(ecx * 0x45d9f3bu));
            }) },
                { "field chain", &Program::FieldChain, n(50e6), [](std::uint32_t count)
            {
                const auto tail = count % 4;
                return count / 4 * 10 + tail * (tail + 1) / 2;
            } },
                { "x87 truncation call", &Program::TruncateCall, n(30e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx * 0x45d9f3bu;
                ebx += value;
                ebx ^= 0u - (value >> 31);
            }) },
                { "conditional sum", &Program::ConditionalSum, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 2)
                    ebx += ecx;
                if (ebx > ecx)
                    ++ebx;
                ebx += ecx;
            }) },
                { "getter call", &Program::GetterCall, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "sign guard", &Program::SignGuard, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx * 0x10000001u;
                if (!(value >> 31))
                    ebx = (ebx + value) ^ ecx;
            }) },
                { "guarded globals", &Program::GuardedGlobals, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 31)
                    ebx += ecx;
            }) },
                { "global counter", &Program::GlobalCounter, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx + 1) & 0xffff;
            }) },
                { "unpredictable branch", &Program::Branches, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t)
            {
                edi = LCG(edi);
                if (edi & 0x10000)
                {
                    ebx += 3;
                }
                else
                {
                    ebx ^= 0x55;
                }
            }) },
                { "integer guards", &Program::IntegerGuards, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 63;
                if (value > 1 && value < 63)
                    ebx += value;
            }) },
                { "shift flags", &Program::ShiftFlags, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto carry = ebx >> 31;
                const auto overflow = carry ^ ((ebx >> 30) & 1);
                ebx = (2 * ebx + ecx + carry) ^ overflow;
            }) },
                { "variable shift carry", &Program::ShiftCarry, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto wide = std::uint64_t{ 0x89221133 } << (ecx & 31);
                ebx += std::uint32_t(wide) + ((wide >> 32) & 1u);
            }) },
                { "variable shifts", &Program::BitMask, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t ecx)
            {
                const auto shift = ecx & 31;
                ebx += (edi >> shift) | (1u << shift);
            }) },
                { "byte bounds", &Program::ByteBounds, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (std::uint8_t(ecx) >= 3 && std::int8_t(ecx) >= -4 && std::uint8_t(ecx >> 8) != 3)
                    ebx += ecx;
            }) },
                { "stack pairs", &Program::StackPairs, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t& esi, std::uint32_t ecx)
            {
                std::swap(edi, esi);
                ebx += ecx + esi;
            }) },
                { "byte masks", &Program::ByteMasks, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx & ~255u) | (~ecx & 7) | 0x4000;
            }) },
                { "byte flags", &Program::ByteFlags, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx & 0xffff0000u) | 0x100;
                ebx += (ecx & 0xffff0000u) | ((ecx & 0x80) << 1) | ((ecx & 0x4400) != 0);
            }) },
                { "case ladder", &Program::Cases, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 15;
                ebx += value >= 3 && value <= 7 ? 1 : 2;
            }) },
                { "positive guards", &Program::Positive, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 63;
                if (value > 2 && ((value - 2) & 7))
                    ebx += value - 2;
            }) },
                { "range guards", &Program::RangeGuards, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 63;
                if (value >= 2 && value <= 61)
                    ebx += value;
            }) },
                { "scheduled guards", &Program::Scheduled, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 63;
                if (value && value < 32 && value != 15)
                    ebx += value + 1;
            }) },
                { "scheduled range", &Program::ScheduledRange, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 63;
                if (value >= 2 && value <= 61)
                    ebx += value;
            }) },
                { "scheduled select", &Program::ScheduledSelect, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 63;
                ebx = (ebx + std::min(value, 32u) + 1) ^ ((value >> 2) & 1);
            }) },
                { "count selected", &Program::CountSelect, n(5e6), [](std::uint32_t iterations)
            {
                return iterations * 31;
            } },
                { "count scalar", &Program::CountScalar, n(5e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += std::min((ecx & 63u) + 1, 32u);
            }) },
                { "count search", &Program::CountSearch, n(5e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += std::min(ecx & 63u, 32u);
            }) },
                { "count up 32", &Program::CountUp, n(5e6), CountSum },
                { "count up memory", &Program::MemoryLimit, n(5e6), CountSum },
                { "count up table", &Program::IndexedLoop, n(10e6), [](std::uint32_t iterations)
            {
                // Sum the sixteen entries 3*i + 1.
                return iterations * (3u * 15 * 16 / 2 + 16);
            } },
                { "count down store", &Program::ScheduledLoop, n(5e6), [](std::uint32_t iterations)
            {
                return iterations * (32u * 33 / 2);
            } },
                { "byte scan 7", &Program::ShortScan, n(10e6), [](std::uint32_t iterations)
            {
                return iterations * 8;
            } },
                { "byte scan 127", &Program::LongScan, n(2e6), [](std::uint32_t iterations)
            {
                return iterations * 128;
            } },
                { "byte copy 7", &Program::ShortCopy, n(10e6), [](std::uint32_t iterations)
            {
                return iterations * 8;
            } },
                { "byte copy 127", &Program::LongCopy, n(2e6), [](std::uint32_t iterations)
            {
                return iterations * 128;
            } },
                { "byte scan 32", &Program::ByteScan, n(5e6), [](std::uint32_t iterations)
            {
                return iterations * 33;
            } },
                { "product unsigned div", &Program::Divide, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = (ebx + ecx / edi) ^ (ecx % edi);
            }) },
                { "product signed div", &Program::SignedDivide, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = static_cast<std::int32_t>(0u - ecx);
                const auto divisor = static_cast<std::int32_t>(edi);
                ebx = (ebx + value / divisor) ^ (value % divisor);
            }) },
                { "copy arithmetic", &Program::CopyArithmetic, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto product = ecx * 112;
                ebx = ((ebx + product) ^ (product + 1)) - ecx;
            }) },
                { "product wide mul", &Program::WideMultiply, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t ecx)
            {
                const auto product = std::uint64_t(ecx) * edi;
                ebx = (ebx + std::uint32_t(product)) ^ std::uint32_t(product >> 32);
            }) },
                { "live compare", &Program::LiveCompare, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto x = ecx & 255;
                if (x != 127)
                    ebx += std::min(x, 127u);
            }) },
                { "compare and select", &Program::Select, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 127;
                ebx += std::min(value, 63u) + (value < 63);
            }) },
                { "byte select", &Program::ByteSelect, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 255;
                ebx += std::min(value, 127u) + (value < 127);
            }) },
                { "borrow mask", &Program::Mask, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 7)
                    ebx += ecx;
            }) },
                { "call stack cleanup", &Program::StackCleanup, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "return frame", &Program::FrameReturn, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "return pair", &Program::PairReturn, n(50e6), CallOne },
                { "call direct", &Program::CallDirect, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
            {
                ebx += ebx;
            }) },
                { "call series", &Program::CallSeries, n(40e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
            {
                ebx += 2 * ebx + 4;
            }) },
                { "call arguments", &Program::CallArguments, n(40e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx + 2;
            }) },
                { "call guard", &Program::CallGuard, n(40e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 7)
                    ebx += (ecx & 7) + 1;
            }) },
                { "call indirect", &Program::CallIndirect, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ebx + (ecx & 15) * 3 + 1;
            }) },
                { "rep stosd 44 B", &Program::StringFill44, n(20e6), CopyOffset },
                { "rep stosd 64 B", &Program::StringFill64, n(20e6), CopyOffset },
                { "rep stosd 256 B", &Program::StringFill256, n(20e6), CopyOffset },
                { "rep movsd 256 B", &Program::StringCopy, n(20e6), CopyOffset },
                { "rep movsd 32 B", &Program::StringCopy32, n(20e6), CopyOffset },
                { "rep movsd 64 B", &Program::StringCopy64, n(20e6), CopyOffset },
                { "rep movsd 28 B", &Program::StringCopy28, n(20e6), CopyOffset },
                { "rep movsd 124 B", &Program::StringCopy124, n(20e6), CopyOffset },
                { "rep movsd 272 B", &Program::StringCopy272, n(20e6), CopyOffset },
                { "field stores", &Program::FieldStores, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "vector movaps", &Program::AlignedStore, n(200e6), std::identity{} },
                { "vector movups", &Program::UnalignedStore, n(200e6), std::identity{} },
                { "vector lanes mixed", &Program::MixedLanes, n(50e6), RebuildVector },
                { "vector lanes stored", &Program::StoredLanes, n(50e6), RebuildVector },
                { "vector root", &Program::VectorRoot, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx & 1023;
            }) },
                { "vector stack", &Program::StackReload, n(100e6), std::identity{} },
                { "sse scalar", &Program::SSE, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                float value = static_cast<float>(ecx & 1023);
                value *= value;
                value += value;
                ebx += static_cast<std::uint32_t>(static_cast<std::int32_t>(value));
            }) },
                { "movemask floats", &Program::SignMask, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += 15 * ((ecx * 0x41c64e6du) >> 31);
            }) },
                { "movemask bytes", &Program::ByteSignMask, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto word = ecx * 0x41c64e6du;
                for (unsigned i = 0; i < 4; ++i)
                    ebx += ((word >> (i * 8 + 7)) & 1) * (0x1111u << i);
            }) },
                { "large push", &Program::LargePush, n(100e6), MixConstants },
                { "large move", &Program::LargeMove, n(100e6), MixConstants },
                { "field extract", &Program::ExtractField, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx >> 16) & 255) * 65537 + ecx;
            }) },
                { "field position", &Program::PositionField, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx & 15) << 6) | (ecx & 63);
            }) },
                { "fold shift add", &Program::ShiftAdd, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx << 5) + ecx) ^ 7;
            }) },
                { "signed field", &Program::SignedField, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx & 0x1ffffu) ^ 0x10000u) - 0x10000u - ecx;
            }) },
                { "fold clear mask", &Program::ClearMask, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = (~ebx & ecx) + edi;
            }) },
                { "fold negate mask", &Program::NegateMask, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((0u - ebx) & ecx) + edi;
            }) },
                { "fold shift xor", &Program::ShiftLogic, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx >> 3) ^ ecx) + ecx;
            }) },
                { "loaded byte test", &Program::FieldTest, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                if (ecx & 255)
                    ebx += ecx;
            }) },
                { "sse flags", &Program::FloatFlags, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                // Zero, quiet NaN, negative infinity and a positive finite value.
                constexpr unsigned flags[] = { 256, 258, 1, 0 };
                ebx += (ecx & 3) * 0x7fc00000u + flags[ecx & 3];
            }) },
                { "x87 status", &Program::FloatStatus, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = ecx & 3;
                ebx += value == 0 ? 0x100 : value == 1 ? 0x4000
                                                       : 0;
            }) },
                { "packed select", &Program::PackedSelect, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = (std::int32_t(ebx) > std::int32_t(ecx) ? ebx : ecx) ^ 0x80000000u;
            }) },
                { "lane dword", &Program::MoveDword, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "lane halves", &Program::MoveHalf, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "field nibbles", &Program::Nibbles, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx & ~255u) | ((ebx & 15) << 4) | ((ebx >> 4) & 15)) + ecx;
            }) },
                { "field shift", &Program::ByteIndex, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = ((ebx & ~255u) | ((ebx << (ecx & 31)) & 255)) + ecx;
            }) },
                { "carry chain", &Program::CarryChain, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto sum = std::uint64_t(ebx) + 0x71234567u;
                ebx = std::uint32_t(sum) + ecx + std::uint32_t(sum >> 32);
            }) },
                { "carry sign", &Program::BorrowSign, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ebx < ecx ? 0xffffffffu : 1u;
            }) },
                { "scalar reload bits", &Program::ScalarBits, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx;
            }) },
                { "scalar reload sum", &Program::ScalarSum, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx = (ebx & 1023) * 2 + ecx;
            }) },
                { "scalar spill", &Program::ScalarSpill, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                // Doubling a number in [1, 2) increments just its exponent.
                ebx += 0x40000000u | ((ecx ^ ebx) & 0x007fffff);
            }) },
                { "scalar stores", &Program::ScalarStores, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx ^ 12345u;
            }) },
                { "sse clamp", &Program::Clamp, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += std::clamp(ecx & 255, 64u, 192u);
            }) },
                { "sse scalar chain", &Program::ScalarChain, n(100e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto x = ecx & 1023;
                ebx += 2 * x * x - x;
            }) },
                { "stack broadcast", &Program::StackBroadcast, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
            {
                ebx += (ebx & 1023) + 1;
            }) },
                { "load broadcast", &Program::LoadBroadcast, n(50e6), [](std::uint32_t count)
            {
                return count * count;
            } },
                { "sse shuffle pair", &Program::ShufflePair, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ecx ^ 12345;
            }) },
                { "sse length squared", &Program::LengthSquared, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto x = ecx & 1023;
                ebx += x * x + 2 * (x + 1) * (x + 1);
            }) },
                { "status zero", &Program::StatusZero, n(50e6), EqualZero },
                { "status parity", &Program::StatusParity, n(50e6), EqualZero },
                { "pop parity", &Program::PopParity, n(50e6), EqualZero },
                { "pop branch", &Program::PopBranch, n(50e6), EqualZero },
                { "float parity", &Program::FloatParity, n(50e6), EqualZero },
                { "sse bounds", &Program::Bounds, n(50e6), Bounds },
                { "sse bounds scheduled", &Program::ScheduledBounds, n(50e6), Bounds },
                { "x87 call return", &Program::FloatCall, n(30e6), DoubleScalar },
                { "x87 scalar return", &Program::ScalarReturn, n(50e6), DoubleScalar },
                { "x87 absolute bound", &Program::AbsoluteBound, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto x = ecx & 1023;
                if (x >= 256 && x <= 768)
                    ebx += ecx;
            }) },
                { "x87 stack return", &Program::StackReturn, n(50e6), DoubleScalar },
                { "x87 precision", &Program::Precision, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                const auto value = static_cast<float>(ecx & 1023) * std::bit_cast<float>(0x3b808081u);
                ebx += std::bit_cast<std::uint32_t>(value * value);
            }) },
                { "x87 integer spill", &Program::IntegerSpill, n(50e6), IntegerSpill(false) },
                { "x87 integer chain", &Program::IntegerChain, n(50e6), IntegerSpill(true) },
                { "x87", &Program::X87, n(50e6), Folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx & 1023) * (ecx & 1023);
            }) },
                { "call plain (baseline)", &Program::CallPlain, n(100e6), CallOne },
                { "call host binding", &Program::CallBound, n(30e6), CallOne },
                { "call host binding, lean", &Program::CallBoundLean, n(30e6), CallOne },
                { "call nested", &Program::CallNested, n(5e6), CallOne },
                { "call nested, two args", &Program::CallNestedStack, n(5e6), CallOne },
                { "call hookFunction", &Program::CallHooked, n(30e6), CallOne },
                { "call hookReturn", &Program::CallReturned, n(30e6), CallOne },
                { "hookInstruction loop", &Program::InstructionLoop, n(30e6), [](std::uint32_t count)
            {
                return count * 3;
            } },
            };
        }

#if defined(__aarch64__)
        /// The same conversion as the generated helper, at its entry or its call.
        class TruncateRule final : public translate::Rule
        {
        public:
            /// @param target The generated helper.
            explicit TruncateRule(guest::Address target) :
                entry(target)
            {
            }

            std::string_view GetName() const noexcept override
            {
                return "truncate";
            }

            std::uint32_t Match(const translate::RuleContext& context) const override
            {
                const auto& ins = context.GetInstruction();
                if (ins.Address == entry)
                    return 5;
                const auto& dst = ins.Operands[0];
                return ins.Instruction.mnemonic == ZYDIS_MNEMONIC_CALL && dst.type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                               ins.GetNextAddress() + std::uint32_t(dst.imm.value.s) == entry
                           ? InlineCall
                           : 0;
            }

            bool Translate(translate::RuleEmitter& emitter, std::uint32_t count) const override
            {
                auto& a = emitter.GetAssembler();
                const auto value = emitter.TruncateFloat();
                a.mov(asmjit::a64::w0, value.w());
                a.lsr(asmjit::a64::x2, value, 32);
                if (count != 1)
                    emitter.ReturnFromFunction(0);
                return true;
            }

        private:
            guest::Address entry; ///< Guest destination.
        };
#endif

        /// A timed run of an entry.
        struct Timed
        {
            double Seconds;       ///< How long the run took.
            std::uint32_t Result; ///< The checksum in EAX.
            bool Returned;        ///< Whether the call returned, without which Result means nothing.
        };

        /// Calls an entry and times the call.
        ///
        /// @param machine The machine the program is loaded in.
        /// @param entry The entry called, cdecl.
        /// @param count The count it is given.
        /// @return The run.
        Timed Time(guest::Machine& machine, guest::Address entry, std::uint32_t count)
        {
            const std::uint32_t stack[] = { count };
            const Clock::time_point start = Clock::now();
            const guest::CallResult result = machine.Call(entry, stack);
            const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
            return { seconds, result.EAX, result.Status == guest::CallStatus::Returned };
        }

        /// Binds and hooks the program's targets as its kernels expect: each binding and hook
        /// of a function adds one to EAX, and the other hooks do nothing.
        ///
        /// @param machine The machine the program is loaded in.
        /// @param program The program.
        void AddHooks(guest::Machine& machine, const Program& program)
        {
            const auto increment = [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetRegister(guest::Register::EAX) + 1);
            };
            machine.BindFunction(program.BoundTarget, increment, guest::CallingConvention::Cdecl, 0);
            constexpr guest::BindingTraits Lean{ .KeepXMM = false, .UseHostControl = false, .KeepFlags = false };
            machine.BindFunction(program.LeanBoundTarget, increment, guest::CallingConvention::Cdecl, 0, Lean);
            machine.BindFunction(program.NestedTarget, [target = program.Increment](guest::CallFrame& frame)
            {
                frame.Call(target, {});
            }, guest::CallingConvention::Cdecl, 0, Lean);
            machine.BindFunction(program.NestedStackTarget, [target = program.Increment](guest::CallFrame& frame)
            {
                // The callee ignores these, so the difference measures passing them.
                const std::uint32_t arguments[] = { 1, 2 };
                frame.Call(target, arguments);
            }, guest::CallingConvention::Cdecl, 0, Lean);
            hook::Manager& hooks = machine.GetHookManager();
            hooks.HookFunction(program.HookedTarget, increment, guest::CallingConvention::Cdecl, 0);
            hooks.HookReturn(program.ReturnedTarget, [](guest::CallFrame&)
            {
            }, guest::CallingConvention::Cdecl, 0);
            hooks.HookInstruction(program.HookedInstruction, [](hook::InstructionContext&)
            {
            });
        }

        /// Generates, loads and runs the benchmark, and prints its results.
        ///
        /// @param options What to run and how.
        /// @return 0 where every result checked is right, or 1 where one is wrong or the image
        ///         did not load.
        int RunAll(const Options& options)
        {
            const Clock::time_point generating = Clock::now();
            const Program program = Generate(options.Functions, options.Seed);
            const double generation = std::chrono::duration<double>(Clock::now() - generating).count();
            std::println("bJIT synthetic benchmark · {} functions, {:.2f} MB of code, generated in {:.2f} s · seed {}", program.Functions, program.Code.size() / 1048576.0, generation, options.Seed);

            guest::Machine machine;
            if (options.Workers)
            {
                static_cast<void>(machine.SetTranslationWorkers(*options.Workers));
            }
            auto image = xbe::File::Parse(BenchmarkImage::Build(program.Code));
            if (!image)
            {
                std::println(stderr, "cannot parse the image: {}", image.error().Message);
                return 1;
            }
            if (auto loaded = machine.LoadXBE(std::move(*image)); !loaded)
            {
                std::println(stderr, "cannot load the image: {}", loaded.error().Message);
                return 1;
            }
            std::println("guest addressing: {}", guest::GetAddressing() == guest::Addressing::Based ? "based" : "identity");
            AddHooks(machine, program);
            if (!options.Dump.empty())
            {
                if (auto dumping = machine.SetTranslationDump(options.Dump); !dumping)
                {
                    std::println(stderr, "{}", dumping.error().Message);
                    return 1;
                }
            }

            int failures = 0;
            std::println("\n{:<24} {:>12} {:>12} {:>10} {:>10}  {}", "micro kernel", "iterations", "cold ms", "ns/iter", "M iter/s", "check");
            for (const Micro& micro : Micros(options.Scale))
            {
                if (!options.Only.empty() && !micro.Name.contains(options.Only))
                {
                    continue;
                }
                const guest::Address entry = program.*(micro.Entry);
#if defined(__aarch64__)
                translate::RuleID rule{};
                if (entry == program.TruncateCall)
                    rule = machine.AddTranslationRule(std::make_shared<TruncateRule>(program.TruncateTarget));
#endif
                const Timed cold = Time(machine, entry, 1000);
                double best = 1e300;
                Timed warm{};
                for (std::uint32_t repeat = 0; repeat < options.Repeats; repeat++)
                {
                    warm = Time(machine, entry, micro.Iterations);
                    best = std::min(best, warm.Seconds);
                }
#if defined(__aarch64__)
                if (rule != translate::RuleID{} && !machine.RemoveTranslationRule(rule))
                    return 1;
#endif
                const bool correct = warm.Returned && cold.Returned && (!micro.Reference || (micro.Reference(micro.Iterations) == warm.Result && micro.Reference(1000) == cold.Result));
                failures += correct ? 0 : 1;
                std::println("{:<24} {:>12} {:>12.3f} {:>10.3f} {:>10.1f}  {}", micro.Name, micro.Iterations, cold.Seconds * 1e3, best * 1e9 / micro.Iterations, micro.Iterations / best / 1e6, correct ? "ok" : "WRONG");
            }

            if (!options.Only.empty())
            {
                return failures == 0 ? 0 : 1;
            }
            std::println("\nmacro program · {} roots a pass, each into middle and leaf functions", program.Roots);
            const Timed cold = Time(machine, program.Driver, 1);
            std::println("first pass, translating: {:>10.1f} ms  ({:.0f} functions/s translated and run)", cold.Seconds * 1e3, program.Functions / cold.Seconds);
            double best = 1e300;
            Timed warm{};
            for (std::uint32_t repeat = 0; repeat < options.Repeats; repeat++)
            {
                warm = Time(machine, program.Driver, options.Passes);
                best = std::min(best, warm.Seconds);
            }
            failures += warm.Returned && cold.Returned ? 0 : 1;
            std::println("warm, {} passes:          {:>10.1f} ms  ({:.2f} ms a pass, {:.1f} ns a root call)", options.Passes, best * 1e3, best * 1e3 / options.Passes, best * 1e9 / options.Passes / program.Roots);
            std::println("checksum {:08X} (equal across modes and builds for one seed and pass count)", warm.Result);
            return failures == 0 ? 0 : 1;
        }

        /// Reads a number from an option's value.
        ///
        /// @tparam Number The number's type, integral or floating-point.
        /// @param text The value.
        /// @param value Takes the number.
        /// @return Whether an integer was read; a floating-point value always is, and std::stod
        ///         throws where @p text is not a number.
        template <typename Number>
        bool Parse(std::string_view text, Number& value)
        {
            if constexpr (std::is_floating_point_v<Number>)
            {
                value = std::stod(std::string(text));
                return true;
            }
            return std::from_chars(text.data(), text.data() + text.size(), value).ec == std::errc{};
        }
    }
}

/// Runs the benchmark with the options given.
///
/// --functions N, --seed S, --passes P (macro), --scale X (micro iterations), --repeats R,
/// --only NAME for the micro kernels whose names contain NAME,
/// --based for based guest addressing, --magnum for the optimizer,
/// --dump-translation FOLDER to write each translation's guest code and host code there,
/// --workers N for how many threads translate ahead of the guest.
///
/// @param argc The count of arguments in @p argv.
/// @param argv The program's name, then the options.
/// @return 0 where every result checked is right, or 1 where a result or an option is wrong
///         or the image does not load.
int main(int argc, char** argv)
{
    bjit::benchmarks::Options options;
    for (int index = 1; index < argc; index++)
    {
        const std::string_view argument = argv[index];
        const std::string_view value = index + 1 < argc ? argv[index + 1] : "";
        bool parsed = true;
        if (argument == "--based")
        {
            if (auto set = bjit::guest::SetAddressing(bjit::guest::Addressing::Based); !set)
            {
                std::println(stderr, "cannot use based addressing: {}", set.error().Message);
                return 1;
            }
            continue;
        }
        if (argument == "--magnum")
        {
            bjit::magnum::SetMode(bjit::magnum::Mode::AtTranslation);
            continue;
        }
        if (argument == "--functions")
        {
            parsed = bjit::benchmarks::Parse(value, options.Functions);
        }
        else if (argument == "--seed")
        {
            parsed = bjit::benchmarks::Parse(value, options.Seed);
        }
        else if (argument == "--passes")
        {
            parsed = bjit::benchmarks::Parse(value, options.Passes);
        }
        else if (argument == "--scale")
        {
            parsed = bjit::benchmarks::Parse(value, options.Scale);
        }
        else if (argument == "--dump-translation")
        {
            options.Dump = value;
            parsed = !value.empty();
        }
        else if (argument == "--only")
        {
            options.Only = value;
        }
        else if (argument == "--repeats")
        {
            parsed = bjit::benchmarks::Parse(value, options.Repeats);
        }
        else if (argument == "--workers")
        {
            std::uint32_t workers = 0;
            parsed = bjit::benchmarks::Parse(value, workers);
            options.Workers = workers;
        }
        else
        {
            std::println(stderr, "unknown option {}", argument);
            return 1;
        }
        if (!parsed)
        {
            std::println(stderr, "{} takes a value", argument);
            return 1;
        }
        index++;
    }
    return bjit::benchmarks::RunAll(options);
}
