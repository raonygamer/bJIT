#include "Check.hpp"
#include "SyntheticXBE.hpp"

#include <bjit/Magnum.hpp>
#include <bjit/guest/Machine.hpp>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Machine code is laid out one instruction per line, which the formatter would reflow.
// clang-format off

namespace bjit::tests
{
    namespace
    {
        /// A line the log was given.
        struct Line
        {
            LogCategory Category; ///< The category the line was logged under.
            std::string Text;     ///< The line's text.
        };

        const TestCase LogsCategoriesAsked("The log tells of the categories asked for, and only those", []
        {
            if (!LogBuilt())
            {
                return;
            }
            constexpr std::uint8_t Code[] = {
                0x89, 0x44, 0x24, 0xF0,       // mov [esp-0x10], eax
                0x0F, 0x28, 0x44, 0x24, 0xF0, // movaps xmm0, [esp-0x10]
                0xC3,                         // ret
            };
            std::mutex mutex;
            std::vector<Line> lines;
            const magnum::Mode mode = magnum::GetMode();
            magnum::SetMode(magnum::Mode::AtTranslation);
            {
                guest::Machine recompiler;
                BJIT_CHECK(recompiler.LoadXBE(xbe::File::Parse(SyntheticXBE::Build(Code)).value()));
                recompiler.SetLog([&](LogCategory category, std::string_view text)
                {
                    std::scoped_lock lock(mutex);
                    lines.push_back({ category, std::string(text) });
                }, LogCategory::Translation | LogCategory::Optimization);
                BJIT_CHECK(recompiler.Run());
            }
            magnum::SetMode(mode);
            const auto has = [&](LogCategory category, std::string_view text)
            {
                return std::ranges::any_of(lines, [&](const Line& line)
                {
                    return line.Category == category && line.Text.find(text) != std::string::npos;
                });
            };
            BJIT_CHECK(has(LogCategory::Translation, "Translate 0x00011000 → "));
            BJIT_CHECK(has(LogCategory::Optimization, "loads rebuilt 1"));
            BJIT_CHECK(std::ranges::none_of(lines, [](const Line& line)
            {
                return line.Category == LogCategory::Linking || line.Category == LogCategory::Invalidation;
            }));
        });
    }
}
