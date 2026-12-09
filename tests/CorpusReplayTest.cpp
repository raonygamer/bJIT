#include "CorpusReplay.hpp"
#include "Check.hpp"

#include "bil/Builder.hpp"
#include "execute/CapturedBlock.hpp"
#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <system_error>

namespace bjit::tests
{
    namespace
    {
        // A block that reads the guest's memory, writes it and leaves by a linked exit,
        // captured with the state and the memory it reads.
        CapturedBlock capturedBlock()
        {
            const bil::StateLayout& layout = lift::guestLayout();
            CapturedBlock block;
            block.Code = bil::Block{ .Layout = &layout, .Start = 0x00011000, .Operations = {} };
            {
                bil::Builder builder(block.Code);
                builder.setSource(0x00011000);
                const bil::Value address = builder.getState(lift::slots::ESP);
                const bil::Value value = builder.load(bil::Type::I32, address, bil::Ordering::Local);
                builder.setSource(0x00011003);
                const bil::Value sum = builder.binary(bil::Opcode::Add, value, builder.getState(lift::slots::EAX));
                builder.setState(lift::slots::EAX, sum);
                builder.store(address, sum, bil::Ordering::Local);
                builder.jump(0x00011010);
            }
            // The control words are a thread's first: the x87's is never without its bit
            // that is always set, which the host's would give it.
            ThreadContext state{};
            state.EFLAGS = 0x202;
            state.MXCSR = 0x1F80;
            state.FPUControl = 0x27F;
            state.GPR[lift::slots::EAX] = 0x12345678;
            state.GPR[lift::slots::ESP] = 0x00020FFE;
            block.State.resize(sizeof(ThreadContext));
            std::memcpy(block.State.data(), static_cast<const void*>(&state), sizeof(ThreadContext));
            // The access is across two pages, the second of which the capture has nothing of
            // but the bytes read.
            block.Memory.push_back({ .At = 0x00020FFE, .Data = { std::byte{ 1 }, std::byte{ 2 }, std::byte{ 3 }, std::byte{ 4 } } });
            return block;
        }

        const TestCase s_ReplaysCaptures("A corpus replays where its blocks leave the same lowered as interpreted; a file that is no block is unusable, and a corpus of none shows nothing", []
        {
            std::error_code error;
            // A folder of this run's own: the modes' runs are side by side.
            const std::filesystem::path folder = std::filesystem::temp_directory_path(error) / std::format("bJITTests-replay-{}", reinterpret_cast<std::uintptr_t>(&error));
            std::filesystem::create_directories(folder, error);
            const std::filesystem::path captured = folder / "00011000.block";
            const std::filesystem::path broken = folder / "00000000.block";
            std::filesystem::remove(broken, error);
            BJIT_CHECK(writeCapturedBlock(capturedBlock(), captured));

            const CorpusReplay one = replayCorpus(folder, {});
            BJIT_CHECK(one.Blocks == 1 && one.Differing == 0 && one.Unusable == 0 && one.Lines.empty());
            BJIT_CHECK(one.agreed());

            const CorpusReplay none = replayCorpus(folder, "00012000");
            BJIT_CHECK(none.Blocks == 0 && !none.agreed());

            {
                std::ofstream file(broken, std::ios::binary);
                file << "no block";
            }
            const CorpusReplay two = replayCorpus(folder, {});
            BJIT_CHECK(two.Blocks == 2 && two.Differing == 0 && two.Unusable == 1);
            BJIT_CHECK(two.Lines.size() == 1 && two.Lines.front().starts_with("unreadable 00000000.block: "));
            BJIT_CHECK(!two.agreed());

            const CorpusReplay missing = replayCorpus(folder / "none", {});
            BJIT_CHECK(missing.Blocks == 0 && missing.Lines.size() == 1 && !missing.agreed());

            std::filesystem::remove_all(folder, error);
        });
    }
}
