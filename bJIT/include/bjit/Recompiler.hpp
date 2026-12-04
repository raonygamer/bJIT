#pragma once

#include <bjit/Error.hpp>
#include <bjit/Execution.hpp>
#include <bjit/Export.hpp>
#include <bjit/xbe/XBEImage.hpp>

#include <filesystem>
#include <memory>
#include <string_view>

namespace bjit
{
    BJIT_API std::string_view version() noexcept;

    // Runs one title in this process. The title's memory occupies its own fixed addresses,
    // so a process holds one loaded title at a time.
    class Recompiler
    {
    public:
        BJIT_API Recompiler();
        BJIT_API ~Recompiler();
        BJIT_API Recompiler(Recompiler&&) noexcept;
        BJIT_API Recompiler& operator=(Recompiler&&) noexcept;
        Recompiler(const Recompiler&) = delete;
        Recompiler& operator=(const Recompiler&) = delete;

        // Maps the image at its base address with its preloaded sections.
        BJIT_API Result<void> loadXBE(const std::filesystem::path& path);
        BJIT_API Result<void> loadXBE(XBEImage image);

        // The loaded image, or null.
        BJIT_API const XBEImage* image() const noexcept;

        // Runs the loaded image's entry point on a new main thread until the thread stops:
        // it returns, faults, or reaches code bJIT cannot run yet. The thread's memory stays
        // mapped until the next run or until the Recompiler is destroyed.
        BJIT_API Result<StopInfo> run();

    private:
        struct State;
        std::unique_ptr<State> m_State;
    };
}
