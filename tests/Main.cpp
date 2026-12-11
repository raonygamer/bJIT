#include "Check.hpp"
#include "CorpusReplay.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Magnum.hpp>
#include <bjit/Memory.hpp>

#include <bjit/xbe/XBEImage.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <print>
#include <span>
#include <string>
#include <vector>

namespace bjit::tests
{
    namespace
    {
        struct Registered
        {
            std::string Name;
            std::function<void()> Body;
            // Whether it runs only where guest code is translated, only where its
            // instructions are re-encoded, and only where it is lifted to bIL.
            bool TranslationOnly;
            bool ReencodingOnly;
            bool LiftedOnly;
        };

        std::vector<Registered>& registry()
        {
            static std::vector<Registered> s_Registry;
            return s_Registry;
        }

        int s_Failures = 0;

        // The running test's checksum, FNV-1a over what its guest runs left, and whether any
        // run added to it.
        constexpr std::uint64_t ChecksumBasis = 0xCBF29CE484222325;
        std::uint64_t s_Checksum = ChecksumBasis;
        bool s_Summed = false;

        void mix(std::span<const std::byte> bytes)
        {
            for (const std::byte byte : bytes)
            {
                s_Checksum = (s_Checksum ^ static_cast<std::uint8_t>(byte)) * 0x100000001B3;
            }
        }

        template <typename T>
        void mixValue(const T& value)
        {
            mix(std::as_bytes(std::span(&value, 1)));
        }
    }

    void check(bool condition, std::string_view expression, std::source_location location)
    {
        if (!condition)
        {
            s_Failures++;
            std::println(stderr, "{}:{}: check failed: {}", location.file_name(), location.line(), expression);
        }
    }

    Result<StopInfo> run(Recompiler& recompiler)
    {
        Result<StopInfo> stop = recompiler.run();
        s_Summed = true;
        if (!stop)
        {
            mixValue(static_cast<std::uint32_t>(stop.error().Code));
            return stop;
        }
        // Each field only where the stop gives it a meaning.
        mixValue(static_cast<std::uint32_t>(stop->Reason));
        // A fault's registers in no mode: lowered code finds them as its homes hold them
        // (LoweringOptimization::Found), so the tests check those they define one by one.
        if (stop->Reason != StopReason::Fault)
        {
            mixValue(stop->Registers);
        }
        if (stop->Reason == StopReason::Fault)
        {
            mixValue(static_cast<std::uint32_t>(stop->Fault));
            if (stop->Fault == FaultKind::AccessViolation)
            {
                mixValue(stop->FaultAddress);
            }
        }
        if (stop->Reason == StopReason::KernelCall)
        {
            mixValue(stop->KernelOrdinal);
        }
        if (const XBEImage* image = recompiler.image())
        {
            const std::span<const XBESection> sections = image->sections();
            for (std::size_t i = 0; i < sections.size(); i++)
            {
                if (recompiler.isSectionLoaded(i))
                {
                    mix({ toPointer<const std::byte>(sections[i].VirtualAddress), sections[i].VirtualSize });
                }
            }
        }
        return stop;
    }

    TestCase::TestCase(std::string_view name, std::function<void()> body)
    {
        registry().push_back({ std::string(name), std::move(body), false, false, false });
    }

    TranslationTestCase::TranslationTestCase(std::string_view name, std::function<void()> body)
    {
        registry().push_back({ std::string(name), std::move(body), true, false, false });
    }

    ReencodingTestCase::ReencodingTestCase(std::string_view name, std::function<void()> body)
    {
        registry().push_back({ std::string(name), std::move(body), true, true, false });
    }

    LiftedTestCase::LiftedTestCase(std::string_view name, std::function<void()> body)
    {
        registry().push_back({ std::string(name), std::move(body), false, false, true });
    }
}

// --based runs every test with based guest addressing, --magnum with blocks optimized as
// they are translated, --interpreted with guest code interpreted, --lowered with every
// block lowered from bIL, --without=<name> with that one of the lowering's optimizations
// off ("forms") and --with=<name> with one on that does not start so ("resident", "inplace"),
// --expand-all with every operation an expansion exists for expanded where it is lowered
// (LoweringExpansion::All), and --coherence, with --lowered, with lowered blocks checked against the
// interpreter: a test whose blocks differ from it fails, and --capture=<folder> captures
// those blocks there. --checksums prints each test's checksum of what its guest runs left.
// --only=<text> runs only the tests whose names contain text.
//
// --replay=<folder> runs no test: it replays the folder's captured blocks, those whose
// file names contain --only's text, lowered against the interpreter (see CorpusReplay),
// with --based if given, and exits nonzero unless every one agreed.
int main(int argc, char** argv)
{
    std::string_view only;
    std::string_view replayed;
    bool checksums = false;
    // A lowering failure names the stage that broke the rule.
    bjit::setLoweringCheck(bjit::LoweringCheck::EveryStage);
    for (int i = 1; i < argc; i++)
    {
        const std::string_view argument = argv[i];
        if (argument.starts_with("--only="))
        {
            only = argument.substr(7);
        }
        else if (argument == "--checksums")
        {
            checksums = true;
        }
        else if (argument == "--based")
        {
            if (auto set = bjit::setGuestAddressing(bjit::GuestAddressing::Based); !set)
            {
                std::println(stderr, "cannot use based addressing: {}", set.error().Message);
                return 1;
            }
        }
        else if (argument == "--magnum")
        {
            bjit::magnum::setMode(bjit::magnum::Mode::AtTranslation);
        }
        else if (argument == "--interpreted")
        {
            bjit::setExecutionMode(bjit::ExecutionMode::Interpreted);
        }
        else if (argument == "--lowered")
        {
            bjit::setExecutionMode(bjit::ExecutionMode::Lowered);
        }
        else if (argument.starts_with("--without="))
        {
            const bjit::LoweringOptimizations named = bjit::loweringOptimizationNamed(argument.substr(10));
            if (named == 0)
            {
                std::println(stderr, "the lowering has no optimization {}", argument.substr(10));
                return 1;
            }
            bjit::setLoweringOptimizations(bjit::loweringOptimizations() & ~named);
        }
        else if (argument.starts_with("--with="))
        {
            const bjit::LoweringOptimizations named = bjit::loweringOptimizationNamed(argument.substr(7));
            if (named == 0)
            {
                std::println(stderr, "the lowering has no optimization {}", argument.substr(7));
                return 1;
            }
            bjit::setLoweringOptimizations(bjit::loweringOptimizations() | named);
        }
        else if (argument == "--expand-all")
        {
            bjit::setLoweringExpansion(bjit::LoweringExpansion::All);
        }
        else if (argument == "--coherence")
        {
            bjit::setCoherenceReference(bjit::CoherenceReference::Interpreted);
        }
        else if (argument.starts_with("--capture="))
        {
            bjit::setCoherenceCapture(argument.substr(10));
        }
        else if (argument.starts_with("--replay="))
        {
            replayed = argument.substr(9);
        }
        else
        {
            std::println(stderr, "unknown option {}", argument);
            return 1;
        }
    }
    if (!replayed.empty())
    {
#if defined(__x86_64__) || defined(_M_X64)
        const bjit::tests::CorpusReplay replay = bjit::tests::replayCorpus(replayed, only);
        for (const std::string& line : replay.Lines)
        {
            std::println("{}", line);
        }
        std::println("replay {}: {} blocks, {} differ, {} unusable", replayed, replay.Blocks, replay.Differing, replay.Unusable);
        return replay.agreed() ? 0 : 1;
#else
        std::println(stderr, "--replay: this host has no lowering");
        return 1;
#endif
    }
    for (const auto& test : bjit::tests::registry())
    {
        if (!only.empty() && std::string_view(test.Name).find(only) == std::string_view::npos)
        {
            continue;
        }
        const bjit::ExecutionMode mode = bjit::executionMode();
        if ((test.TranslationOnly && mode == bjit::ExecutionMode::Interpreted) || (test.ReencodingOnly && mode == bjit::ExecutionMode::Lowered) || (test.LiftedOnly && mode == bjit::ExecutionMode::Translated))
        {
            std::println("skip {}", test.Name);
            continue;
        }
        const int before = bjit::tests::s_Failures;
        const std::uint64_t differencesBefore = bjit::coherenceDifferences();
        bjit::tests::s_Checksum = bjit::tests::ChecksumBasis;
        bjit::tests::s_Summed = false;
        test.Body();
        if (const std::uint64_t differences = bjit::coherenceDifferences() - differencesBefore; differences != 0)
        {
            bjit::tests::s_Failures++;
            std::println(stderr, "{}: {} checked block runs differ from the interpreter", test.Name, differences);
        }
        if (checksums && bjit::tests::s_Summed)
        {
            std::println("checksum {:016x} {}", bjit::tests::s_Checksum, test.Name);
        }
        std::println("{} {}", bjit::tests::s_Failures == before ? "pass" : "FAIL", test.Name);
        // A test that crashes takes what is buffered with it: the lines before it tell
        // which.
        std::fflush(stdout);
    }
    // Checked against the interpreter, a run that checked nothing has shown nothing.
    if (only.empty() && bjit::coherenceReference() == bjit::CoherenceReference::Interpreted && bjit::coherenceChecks() == 0)
    {
        bjit::tests::s_Failures++;
        std::println(stderr, "--coherence: no block run was checked");
    }
    return bjit::tests::s_Failures == 0 ? 0 : 1;
}
