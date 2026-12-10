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
#include <system_error>

namespace bjit::tests
{
    namespace
    {
        const TestCase s_CapturedBlockReadsBack("A captured block reads back as it was written", []
        {
            const bil::StateLayout& layout = lift::guestLayout();
            CapturedBlock written;
            written.Code = bil::Block{ .Layout = &layout, .Start = 0x00011000, .Operations = {} };
            {
                bil::Builder builder(written.Code);
                builder.setSource(0x00011000);
                const bil::Value address = builder.getState(lift::slots::ESP);
                const bil::Value value = builder.load(bil::Type::I32, address, bil::Ordering::Local);
                builder.setSource(0x00011003);
                const bil::Value sum = builder.binary(bil::Opcode::Add, value, builder.getState(lift::slots::EAX));
                builder.setState(lift::slots::EAX, sum);
                builder.jump(0x00011010);
            }
            written.State.assign(sizeof(ThreadContext), std::byte{ 0 });
            const auto put = [&](std::uint32_t slot, const void* value, std::size_t size)
            {
                std::memcpy(written.State.data() + layout.slot(slot).Home.Offset, value, size);
            };
            const std::uint32_t eax = 0x12345678;
            const std::uint32_t esp = 0x00020000;
            put(lift::slots::EAX, &eax, sizeof(eax));
            put(lift::slots::ESP, &esp, sizeof(esp));
            // ZF set and CF clear, at their bits of EFLAGS.
            const bil::SlotHome status = layout.slot(lift::slots::Status).Home;
            written.State[status.Offset] |= static_cast<std::byte>(1u << static_cast<std::uint32_t>(bil::Flag::ZF));
            written.Memory.push_back({ .At = 0x00020000, .Data = { std::byte{ 1 }, std::byte{ 2 }, std::byte{ 3 }, std::byte{ 4 } } });
            written.Memory.push_back({ .At = 0x00030000, .Data = { std::byte{ 0xFF } } });

            std::error_code error;
            // A folder of this run's own: the modes' runs are side by side.
            const std::filesystem::path folder = std::filesystem::temp_directory_path(error) / std::format("bJITTests-capture-{}", reinterpret_cast<std::uintptr_t>(&error));
            std::filesystem::create_directories(folder, error);
            const std::filesystem::path path = folder / "00011000.block";
            BJIT_CHECK(writeCapturedBlock(written, path));
            const Result<CapturedBlock> read = readCapturedBlock(path);
            std::filesystem::remove_all(folder, error);
            BJIT_CHECK(read);
            if (!read)
            {
                return;
            }
            BJIT_CHECK(read->Code.Layout == &layout);
            BJIT_CHECK(read->Code.Start == written.Code.Start);
            BJIT_CHECK(read->Code.Operations.size() == written.Code.Operations.size());
            for (std::size_t i = 0; i < written.Code.Operations.size() && i < read->Code.Operations.size(); i++)
            {
                const bil::Operation& expected = written.Code.Operations[i];
                const bil::Operation& actual = read->Code.Operations[i];
                BJIT_CHECK(actual.Code == expected.Code && actual.DataType == expected.DataType && actual.Operands == expected.Operands && actual.Immediate == expected.Immediate && actual.Auxiliary == expected.Auxiliary && actual.Source == expected.Source);
            }
            // Only the slots are captured: here, all the state the test set.
            BJIT_CHECK(read->State == written.State);
            BJIT_CHECK(read->Memory.size() == 2);
            if (read->Memory.size() == 2)
            {
                BJIT_CHECK(read->Memory[0].At == 0x00020000 && read->Memory[0].Data == written.Memory[0].Data);
                BJIT_CHECK(read->Memory[1].At == 0x00030000 && read->Memory[1].Data == written.Memory[1].Data);
            }
        });
    }
}
