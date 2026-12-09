#include "execute/CapturedBlock.hpp"

#include "execute/ThreadContext.hpp"
#include "lift/i386/GuestLayout.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace bjit
{
    namespace
    {
        // The file's first bytes: what it is, and the version of its format.
        constexpr std::array<char, 8> Signature = { 'b', 'J', 'I', 'T', 'c', 'a', 'p', '1' };

        struct FileCloser
        {
            void operator()(std::FILE* file) const noexcept
            {
                std::fclose(file);
            }
        };

        using File = std::unique_ptr<std::FILE, FileCloser>;

        // The bytes a slot's value is written as: an i1 as one byte, 0 or 1.
        std::size_t sizeOf(const bil::Slot& slot) noexcept
        {
            return (bil::bitWidth(slot.DataType) + 7) / 8;
        }

        class Writer
        {
        public:
            template <typename T>
            void put(T value)
            {
                const auto* bytes = reinterpret_cast<const std::byte*>(&value);
                m_Bytes.insert(m_Bytes.end(), bytes, bytes + sizeof(T));
            }

            void put(std::string_view name)
            {
                put(static_cast<std::uint8_t>(name.size()));
                const auto* bytes = reinterpret_cast<const std::byte*>(name.data());
                m_Bytes.insert(m_Bytes.end(), bytes, bytes + name.size());
            }

            void put(const std::byte* bytes, std::size_t size)
            {
                m_Bytes.insert(m_Bytes.end(), bytes, bytes + size);
            }

            const std::vector<std::byte>& bytes() const noexcept
            {
                return m_Bytes;
            }

        private:
            std::vector<std::byte> m_Bytes;
        };

        class Reader
        {
        public:
            explicit Reader(std::vector<std::byte> bytes) :
                m_Bytes(std::move(bytes))
            {
            }

            template <typename T>
            bool get(T& value)
            {
                return get(reinterpret_cast<std::byte*>(&value), sizeof(T));
            }

            bool get(std::string& name)
            {
                std::uint8_t size = 0;
                if (!get(size))
                {
                    return false;
                }
                name.resize(size);
                return get(reinterpret_cast<std::byte*>(name.data()), size);
            }

            bool get(std::byte* bytes, std::size_t size)
            {
                if (m_Bytes.size() - m_At < size)
                {
                    return false;
                }
                std::memcpy(bytes, m_Bytes.data() + m_At, size);
                m_At += size;
                return true;
            }

            bool ended() const noexcept
            {
                return m_At == m_Bytes.size();
            }

        private:
            std::vector<std::byte> m_Bytes;
            std::size_t m_At = 0;
        };

        std::optional<bil::Opcode> opcodeNamed(std::string_view name) noexcept
        {
            for (const bil::OpcodeInfo& info : bil::OpcodeTable)
            {
                if (info.Name == name)
                {
                    return info.Code;
                }
            }
            return std::nullopt;
        }

        std::optional<bil::Type> typeNamed(std::string_view name) noexcept
        {
            for (std::size_t type = 0; type < bil::TypeCount; type++)
            {
                if (bil::typeName(static_cast<bil::Type>(type)) == name)
                {
                    return static_cast<bil::Type>(type);
                }
            }
            return std::nullopt;
        }

        std::optional<std::uint32_t> slotNamed(const bil::StateLayout& layout, std::string_view name) noexcept
        {
            for (std::uint32_t number = 0; number < layout.size(); number++)
            {
                if (layout.slot(number).Name == name)
                {
                    return number;
                }
            }
            return std::nullopt;
        }

        std::unexpected<Error> malformed(const std::filesystem::path& path, std::string_view what)
        {
            return fail(ErrorCode::InvalidArgument, std::format("{}: {}", path.string(), what));
        }
    }

    std::uint64_t fingerprint(const bil::Block& code) noexcept
    {
        // FNV-1a, field by field, as the operations' padding is no part of them.
        std::uint64_t hash = 0xCBF29CE484222325;
        const auto mix = [&](std::uint64_t value)
        {
            for (int byte = 0; byte < 8; byte++)
            {
                hash = (hash ^ ((value >> (byte * 8)) & 0xFF)) * 0x100000001B3;
            }
        };
        mix(code.Start);
        for (const bil::Operation& operation : code.Operations)
        {
            mix(static_cast<std::uint64_t>(operation.Code));
            mix(static_cast<std::uint64_t>(operation.DataType));
            for (const std::uint32_t operand : operation.Operands)
            {
                mix(operand);
            }
            mix(operation.Immediate);
            mix(operation.Auxiliary);
            mix(operation.Source);
        }
        return hash;
    }

    Result<void> writeCapturedBlock(const CapturedBlock& block, const std::filesystem::path& path)
    {
        const bil::StateLayout& layout = lift::guestLayout();
        if (block.State.size() != sizeof(ThreadContext))
        {
            return fail(ErrorCode::InvalidArgument, std::format("{}: the state is no ThreadContext", path.string()));
        }
        Writer writer;
        writer.put(Signature);
        writer.put(block.Code.Start);
        writer.put(static_cast<std::uint32_t>(block.Code.Operations.size()));
        for (const bil::Operation& operation : block.Code.Operations)
        {
            writer.put(bil::info(operation.Code).Name);
            writer.put(bil::typeName(operation.DataType));
            writer.put(operation.Operands);
            writer.put(operation.Immediate);
            writer.put(operation.Auxiliary);
            writer.put(operation.Source);
        }
        writer.put(layout.size());
        for (std::uint32_t number = 0; number < layout.size(); number++)
        {
            const bil::Slot& slot = layout.slot(number);
            writer.put(std::string_view(slot.Name));
            const std::byte* home = block.State.data() + slot.Home.Offset;
            if (slot.DataType == bil::Type::I1)
            {
                writer.put(static_cast<std::uint8_t>((static_cast<unsigned>(*home) >> slot.Home.Bit) & 1));
                continue;
            }
            writer.put(home, sizeOf(slot));
        }
        writer.put(static_cast<std::uint32_t>(block.Memory.size()));
        for (const CapturedBlock::Bytes& bytes : block.Memory)
        {
            writer.put(bytes.At);
            writer.put(static_cast<std::uint32_t>(bytes.Data.size()));
            writer.put(bytes.Data.data(), bytes.Data.size());
        }
        const File file(std::fopen(path.string().c_str(), "wb"));
        if (!file || std::fwrite(writer.bytes().data(), 1, writer.bytes().size(), file.get()) != writer.bytes().size())
        {
            return fail(ErrorCode::FileNotWritable, std::format("cannot write {}", path.string()));
        }
        return {};
    }

    Result<CapturedBlock> readCapturedBlock(const std::filesystem::path& path)
    {
        std::vector<std::byte> bytes;
        {
            const File file(std::fopen(path.string().c_str(), "rb"));
            if (!file)
            {
                return fail(ErrorCode::FileNotReadable, std::format("cannot read {}", path.string()));
            }
            std::array<std::byte, 4096> chunk;
            std::size_t read = 0;
            while ((read = std::fread(chunk.data(), 1, chunk.size(), file.get())) != 0)
            {
                bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read));
            }
        }
        Reader reader(std::move(bytes));
        std::array<char, 8> signature{};
        if (!reader.get(signature) || signature != Signature)
        {
            return malformed(path, "not a captured block of this version");
        }
        const bil::StateLayout& layout = lift::guestLayout();
        CapturedBlock block;
        block.Code.Layout = &layout;
        std::uint32_t count = 0;
        if (!reader.get(block.Code.Start) || !reader.get(count))
        {
            return malformed(path, "truncated");
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            std::string opcode;
            std::string type;
            bil::Operation& operation = block.Code.Operations.emplace_back();
            if (!reader.get(opcode) || !reader.get(type) || !reader.get(operation.Operands) || !reader.get(operation.Immediate) || !reader.get(operation.Auxiliary) || !reader.get(operation.Source))
            {
                return malformed(path, "truncated");
            }
            const auto code = opcodeNamed(opcode);
            const auto dataType = typeNamed(type);
            if (!code || !dataType)
            {
                return malformed(path, std::format("operation %{}: no {}.{} in bIL", index, opcode, type));
            }
            operation.Code = *code;
            operation.DataType = *dataType;
        }
        block.State.assign(sizeof(ThreadContext), std::byte{ 0 });
        if (!reader.get(count))
        {
            return malformed(path, "truncated");
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            std::string name;
            if (!reader.get(name))
            {
                return malformed(path, "truncated");
            }
            const auto number = slotNamed(layout, name);
            if (!number)
            {
                return malformed(path, std::format("no slot {} in the guest layout", name));
            }
            const bil::Slot& slot = layout.slot(*number);
            std::byte* home = block.State.data() + slot.Home.Offset;
            if (slot.DataType == bil::Type::I1)
            {
                std::uint8_t bit = 0;
                if (!reader.get(bit))
                {
                    return malformed(path, "truncated");
                }
                *home |= static_cast<std::byte>((bit & 1u) << slot.Home.Bit);
                continue;
            }
            if (!reader.get(home, sizeOf(slot)))
            {
                return malformed(path, "truncated");
            }
        }
        if (!reader.get(count))
        {
            return malformed(path, "truncated");
        }
        for (std::uint32_t index = 0; index < count; index++)
        {
            CapturedBlock::Bytes& range = block.Memory.emplace_back();
            std::uint32_t size = 0;
            if (!reader.get(range.At) || !reader.get(size))
            {
                return malformed(path, "truncated");
            }
            range.Data.resize(size);
            if (!reader.get(range.Data.data(), size))
            {
                return malformed(path, "truncated");
            }
        }
        if (!reader.ended())
        {
            return malformed(path, "bytes after the memory");
        }
        return block;
    }
}
