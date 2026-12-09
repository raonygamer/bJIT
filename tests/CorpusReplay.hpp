#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace bjit::tests
{
    // What replaying a folder of captured blocks found.
    struct CorpusReplay
    {
        // The blocks the folder had, and of them, those that left something else lowered
        // than interpreted, and those that could not be run: unreadable, or with memory
        // that has no place in this guest.
        std::size_t Blocks = 0;
        std::size_t Differing = 0;
        std::size_t Unusable = 0;
        // A line for each block that differs or could not be run: which, and why.
        std::vector<std::string> Lines;

        // Whether every block ran and left the same both ways. A folder with no block has
        // shown nothing.
        bool agreed() const noexcept
        {
            return Blocks != 0 && Differing == 0 && Unusable == 0;
        }
    };

    // Replays a folder of captured blocks (CapturedBlock, as a coherence check captures
    // them), those whose file names contain only: each from the state and the guest memory
    // it was captured with, lowered against the interpreter, with the host's forms and
    // with the generic form alone. What is compared is every slot of guest state, where
    // the guest goes on, and every page the capture names: its bytes, whole, and whether
    // it was marked as written.
    CorpusReplay replayCorpus(const std::filesystem::path& folder, std::string_view only);
}
