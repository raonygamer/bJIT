#include "BenchmarkImage.hpp"
#include "CodeGenerator.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Execution.hpp>
#include <bjit/guest/Machine.hpp>
#include <bjit/hook/Manager.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <print>
#include <string>
#include <string_view>

// A synthetic benchmark of bJIT: micro kernels, each one pattern of guest code, and a macro
// program of tens of thousands of random functions, megabytes of code over 16 MB of data,
// to measure translation and code that misses the caches. Each kernel runs once cold, with
// its translation, then warm; results are checked against references where they are known.
namespace bjit::benchmarks
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        struct Options
        {
            std::uint32_t Functions = 24000;
            std::uint32_t Seed = 1;
            double Scale = 1.0;
            std::uint32_t Passes = 5;
            std::uint32_t Repeats = 3;
            // Runs only the micro kernels whose names contain it, and no macro program,
            // where not empty.
            std::string Only;
            // Where translations are dumped, where not empty; see SetTranslationDump.
            std::filesystem::path Dump;
            // How many threads translate ahead of the guest, where set; see
            // SetTranslationWorkers.
            std::optional<std::uint32_t> Workers;
        };

        struct Micro
        {
            std::string_view Name;
            guest::Address Program::* Entry;
            std::uint32_t Iterations;
            // The checksum of a run of n iterations, or null where none is known.
            std::function<std::uint32_t(std::uint32_t)> Reference;
        };

        std::uint32_t lcg(std::uint32_t value)
        {
            return value * 1664525u + 1013904223u;
        }

        // A kernel's EBX after n iterations of step, which sees ECX counting down from n.
        std::function<std::uint32_t(std::uint32_t)> folding(std::function<void(std::uint32_t& ebx, std::uint32_t& eax, std::uint32_t& edi, std::uint32_t& esi, std::uint32_t ecx)> step)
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

        const auto callOne = folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
        {
            ebx += ebx + 1;
        });

        std::vector<Micro> micros(double scale)
        {
            const auto n = [scale](double base)
            {
                return static_cast<std::uint32_t>(std::max(1.0, base * scale));
            };
            return {
                { "alu chain", &Program::ALU, n(200e6), folding([](std::uint32_t& ebx, std::uint32_t& eax, std::uint32_t&, std::uint32_t&, std::uint32_t)
            {
                eax = lcg(eax);
                eax ^= eax >> 13;
                ebx += eax;
            }) },
                { "memory sequential", &Program::MemorySequential, n(200e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t& esi, std::uint32_t)
            {
                ebx += esi;
                esi = (esi + 1) & ((1u << 20) - 1);
            }) },
                { "memory random 16 MB", &Program::MemoryRandom, n(50e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t)
            {
                edi = lcg(edi);
                ebx += (edi >> 10) & (BenchmarkImage::DataSize / 8 - 1);
            }) },
                { "unpredictable branch", &Program::Branches, n(100e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t& edi, std::uint32_t&, std::uint32_t)
            {
                edi = lcg(edi);
                if (edi & 0x10000)
                {
                    ebx += 3;
                }
                else
                {
                    ebx ^= 0x55;
                }
            }) },
                { "call direct", &Program::CallDirect, n(100e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t)
            {
                ebx += ebx;
            }) },
                { "call indirect", &Program::CallIndirect, n(100e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += ebx + (ecx & 15) * 3 + 1;
            }) },
                { "rep movsd 256 B", &Program::StringCopy, n(20e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx & 1023) << 8;
            }) },
                { "sse scalar", &Program::SSE, n(100e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                float value = static_cast<float>(ecx & 1023);
                value *= value;
                value += value;
                ebx += static_cast<std::uint32_t>(static_cast<std::int32_t>(value));
            }) },
                { "x87", &Program::X87, n(50e6), folding([](std::uint32_t& ebx, std::uint32_t&, std::uint32_t&, std::uint32_t&, std::uint32_t ecx)
            {
                ebx += (ecx & 1023) * (ecx & 1023);
            }) },
                { "call plain (baseline)", &Program::CallPlain, n(100e6), callOne },
                { "call host binding", &Program::CallBound, n(30e6), callOne },
                { "call host binding, lean", &Program::CallBoundLean, n(30e6), callOne },
                { "call hookFunction", &Program::CallHooked, n(30e6), callOne },
                { "call hookReturn", &Program::CallReturned, n(30e6), callOne },
                { "hookInstruction loop", &Program::InstructionLoop, n(30e6), [](std::uint32_t count)
            {
                return count * 3;
            } },
            };
        }

        struct Timed
        {
            double Seconds;
            std::uint32_t Result;
            bool Returned;
        };

        Timed time(guest::Machine& recompiler, guest::Address entry, std::uint32_t count)
        {
            const std::uint32_t stack[] = { count };
            const Clock::time_point start = Clock::now();
            const guest::CallResult result = recompiler.Call(entry, stack);
            const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
            return { seconds, result.EAX, result.Status == guest::CallStatus::Returned };
        }

        void addHooks(guest::Machine& recompiler, const Program& program)
        {
            const auto increment = [](guest::CallFrame& frame)
            {
                frame.SetResult(frame.GetRegister(guest::Register::EAX) + 1);
            };
            recompiler.BindFunction(program.BoundTarget, increment, guest::CallingConvention::Cdecl, 0);
            recompiler.BindFunction(program.LeanBoundTarget, increment, guest::CallingConvention::Cdecl, 0, { .KeepXMM = false, .UseHostControl = false, .KeepFlags = false });
            hook::Manager& hooks = recompiler.GetHookManager();
            hooks.HookFunction(program.HookedTarget, increment, guest::CallingConvention::Cdecl, 0);
            hooks.HookReturn(program.ReturnedTarget, [](guest::CallFrame&)
            {
            }, guest::CallingConvention::Cdecl, 0);
            hooks.HookInstruction(program.HookedInstruction, [](hook::InstructionContext&)
            {
            });
        }

        int runAll(const Options& options)
        {
            const Clock::time_point generating = Clock::now();
            const Program program = generate(options.Functions, options.Seed);
            const double generation = std::chrono::duration<double>(Clock::now() - generating).count();
            std::println("bJIT synthetic benchmark · {} functions, {:.2f} MB of code, generated in {:.2f} s · seed {}", program.Functions, program.Code.size() / 1048576.0, generation, options.Seed);

            guest::Machine recompiler;
            if (options.Workers)
            {
                static_cast<void>(recompiler.SetTranslationWorkers(*options.Workers));
            }
            auto image = xbe::File::Parse(BenchmarkImage::build(program.Code));
            if (!image)
            {
                std::println(stderr, "cannot parse the image: {}", image.error().Message);
                return 1;
            }
            if (auto loaded = recompiler.LoadXBE(std::move(*image)); !loaded)
            {
                std::println(stderr, "cannot load the image: {}", loaded.error().Message);
                return 1;
            }
            addHooks(recompiler, program);
            if (!options.Dump.empty())
            {
                if (auto dumping = recompiler.SetTranslationDump(options.Dump); !dumping)
                {
                    std::println(stderr, "{}", dumping.error().Message);
                    return 1;
                }
            }

            int failures = 0;
            std::println("\n{:<24} {:>12} {:>12} {:>10} {:>10}  {}", "micro kernel", "iterations", "cold ms", "ns/iter", "M iter/s", "check");
            for (const Micro& micro : micros(options.Scale))
            {
                if (!options.Only.empty() && !micro.Name.contains(options.Only))
                {
                    continue;
                }
                const guest::Address entry = program.*(micro.Entry);
                const Timed cold = time(recompiler, entry, 1000);
                double best = 1e300;
                Timed warm{};
                for (std::uint32_t repeat = 0; repeat < options.Repeats; repeat++)
                {
                    warm = time(recompiler, entry, micro.Iterations);
                    best = std::min(best, warm.Seconds);
                }
                const bool correct = warm.Returned && cold.Returned && (!micro.Reference || (micro.Reference(micro.Iterations) == warm.Result && micro.Reference(1000) == cold.Result));
                failures += correct ? 0 : 1;
                std::println("{:<24} {:>12} {:>12.3f} {:>10.3f} {:>10.1f}  {}", micro.Name, micro.Iterations, cold.Seconds * 1e3, best * 1e9 / micro.Iterations, micro.Iterations / best / 1e6, correct ? "ok" : "WRONG");
            }

            if (!options.Only.empty())
            {
                return failures == 0 ? 0 : 1;
            }
            std::println("\nmacro program · {} roots a pass, each into middle and leaf functions", program.Roots);
            const Timed cold = time(recompiler, program.Driver, 1);
            std::println("first pass, translating: {:>10.1f} ms  ({:.0f} functions/s translated and run)", cold.Seconds * 1e3, program.Functions / cold.Seconds);
            double best = 1e300;
            Timed warm{};
            for (std::uint32_t repeat = 0; repeat < options.Repeats; repeat++)
            {
                warm = time(recompiler, program.Driver, options.Passes);
                best = std::min(best, warm.Seconds);
            }
            failures += warm.Returned && cold.Returned ? 0 : 1;
            std::println("warm, {} passes:          {:>10.1f} ms  ({:.2f} ms a pass, {:.1f} ns a root call)", options.Passes, best * 1e3, best * 1e3 / options.Passes, best * 1e9 / options.Passes / program.Roots);
            std::println("checksum {:08X} (equal across modes and builds for one seed and pass count)", warm.Result);
            return failures == 0 ? 0 : 1;
        }

        template <typename Number>
        bool parse(std::string_view text, Number& value)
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

// --functions N, --seed S, --passes P (macro), --scale X (micro iterations), --repeats R,
// --only NAME for the micro kernels whose names contain NAME,
// --based for based guest addressing, --magnum for the optimizer,
// --dump-translation FOLDER to write each translation's guest code and host code there,
// --workers N for how many threads translate ahead of the guest.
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
            parsed = bjit::benchmarks::parse(value, options.Functions);
        }
        else if (argument == "--seed")
        {
            parsed = bjit::benchmarks::parse(value, options.Seed);
        }
        else if (argument == "--passes")
        {
            parsed = bjit::benchmarks::parse(value, options.Passes);
        }
        else if (argument == "--scale")
        {
            parsed = bjit::benchmarks::parse(value, options.Scale);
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
            parsed = bjit::benchmarks::parse(value, options.Repeats);
        }
        else if (argument == "--workers")
        {
            std::uint32_t workers = 0;
            parsed = bjit::benchmarks::parse(value, workers);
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
    return bjit::benchmarks::runAll(options);
}
