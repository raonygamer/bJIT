#include "execute/CoherenceCheck.hpp"

#include "execute/Dispatcher.hpp"
#include "execute/FaultHandler.hpp"
#include "lift/i386/GuestLayout.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Log.hpp>

#include <algorithm>
#include <atomic>
#include <csetjmp>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace bjit
{
    namespace
    {
        // A block's first runs are checked; then it is linked, and runs unchecked.
        constexpr std::uint32_t FirstRuns = 16;
        // What differs is logged for so many runs of a block; later ones are made the
        // interpreter's unlogged.
        constexpr std::uint32_t ReportedRuns = 4;

        std::atomic<std::uint64_t> s_Differences{ 0 };
        std::atomic<std::uint64_t> s_VendorDifferences{ 0 };
        std::atomic<std::uint64_t> s_Checks{ 0 };

        // The blocks captured, by every thread's check, by fingerprint: each once.
        std::mutex s_CapturedMutex;
        std::unordered_set<std::uint64_t> s_Captured;

        // Bytes as the little-endian number they are.
        std::string hexOf(std::span<const std::byte> bytes)
        {
            std::string text;
            for (auto byte = bytes.rbegin(); byte != bytes.rend(); ++byte)
            {
                text += std::format("{:02X}", static_cast<unsigned>(*byte));
            }
            return text;
        }
    }

    std::string_view CoherenceCheck::vendorOf(const Reference& reference) noexcept
    {
        return reference.Vendor ? ", vendor's" : "";
    }

    std::uint64_t coherenceDifferences() noexcept
    {
        return s_Differences.load(std::memory_order_relaxed);
    }

    std::uint64_t coherenceVendorDifferences() noexcept
    {
        return s_VendorDifferences.load(std::memory_order_relaxed);
    }

    std::uint64_t coherenceChecks() noexcept
    {
        return s_Checks.load(std::memory_order_relaxed);
    }

    CoherenceCheck::CoherenceCheck(const ExecutionEnvironment& environment) :
        m_Environment(environment),
        m_NoBlocks(BlockLinker::IndirectEntries, environment.Links.missTarget()),
        m_Expected(std::make_unique<ThreadContext>()),
        m_Capture(environment.CoherenceCapture)
    {
        if (!m_Capture.empty())
        {
            std::error_code error;
            std::filesystem::create_directories(m_Capture, error);
            m_Entry = std::make_unique<ThreadContext>();
            m_Journal.NotesLoads = true;
        }
    }

    void CoherenceCheck::prepare(const ThreadContext& context, Address address, const TranslatedBlock& checked, bool checkable)
    {
        m_Pending = nullptr;
        m_Last = address;
        m_LastChecked = checked.HostStart;
        // Code patched over a watched instruction does what the reference cannot know.
        if (!checkable || !checked.PatchPoints.empty())
        {
            return;
        }
        Reference& reference = m_References[address];
        if (reference.Checked != checked.HostStart)
        {
            reference = Reference{ .Checked = checked.HostStart, .Block = std::nullopt, .Runs = 0, .Reports = 0, .ReadUnspecified = false, .Code = std::nullopt, .Vendor = checked.Vendor };
            bil::Block code;
            auto lifted = m_Environment.BlockTranslator.lift(address, false, m_Capture.empty() ? nullptr : &code);
            if (lifted && *lifted && (*lifted)->Interpreted)
            {
                reference.Block = std::move(**lifted);
                if (!m_Capture.empty())
                {
                    reference.Code = std::move(code);
                }
            }
        }
        const std::uint32_t run = reference.Runs++;
        if (!reference.Block || run >= FirstRuns)
        {
            return;
        }
        std::memcpy(static_cast<void*>(m_Expected.get()), &context, sizeof(ThreadContext));
        m_Expected->Service = ServiceRequest::None;
        if (m_Entry)
        {
            std::memcpy(static_cast<void*>(m_Entry.get()), &context, sizeof(ThreadContext));
        }
        m_Journal.Loads.clear();
        bil::BlockExit exit;
        const bool left = interpret(reference.Block->Interpreted->Code, exit);
        m_Stored.clear();
        for (const bil::MemoryJournal::Store& entry : m_Journal.Stores)
        {
            Stored& stored = m_Stored.emplace_back(Stored{ .At = entry.At, .Size = entry.Size, .After = {} });
            std::memcpy(stored.After.data(), toPointer<const void>(entry.At), entry.Size);
        }
        m_Journal.undo();
        const bil::UnspecifiedRead& unspecified = m_Interpreter.unspecifiedRead();
        if (left && unspecified.Flags != 0 && !reference.ReadUnspecified)
        {
            reference.ReadUnspecified = true;
            m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X}: 0x{:08X} reads flags 0x{:03X} unspecified by 0x{:08X}", address, unspecified.Reader, unspecified.Flags, unspecified.LeftBy);
        }
        // What faults, stops or leaves work for the dispatcher is left to the block itself.
        if (!left || exit.Kind == bil::ExitKind::Stop || m_Expected->Service != ServiceRequest::None)
        {
            return;
        }
        // Only now: an access that faulted was noted, and its memory cannot be read.
        if (!m_Capture.empty())
        {
            noteAccessed();
        }
        m_Pending = &reference;
        m_Block = address;
        m_Next = exit.Target;
    }

    bool CoherenceCheck::settled(Address address, std::uintptr_t checked) const
    {
        const auto found = m_References.find(address);
        return found != m_References.end() && found->second.Checked == checked && found->second.Runs >= FirstRuns;
    }

    bool CoherenceCheck::linkable(Address address, const TranslatedBlock& next) const
    {
        return settled(m_Last, m_LastChecked) && settled(address, next.HostStart);
    }

    std::uintptr_t CoherenceCheck::indirectTable() const noexcept
    {
        return m_Pending != nullptr ? reinterpret_cast<std::uintptr_t>(m_NoBlocks.data()) : m_Environment.Links.table();
    }

    bool CoherenceCheck::interpret(const bil::PreparedBlock& code, bil::BlockExit& exit)
    {
        FaultRecovery recovery;
        const FaultRecovery::Scope recovering(recovery);
        if (setjmp(recovery.Point) != 0)
        {
            return false;
        }
        recovery.Armed = true;
        exit = m_Interpreter.run(code, m_Expected.get(), &m_Journal);
        recovery.Armed = false;
        return true;
    }

    void CoherenceCheck::verify(ThreadContext& context, Address address)
    {
        Reference* const reference = std::exchange(m_Pending, nullptr);
        // Elsewhere, the block went on through code the dispatcher did not see.
        if (!reference || address != m_Next)
        {
            return;
        }
        s_Checks.fetch_add(1, std::memory_order_relaxed);
        const bool slots = slotsDiffer(context, *reference, address);
        const bool memory = memoryDiffers(*reference, address);
        if (slots || memory)
        {
            if (!m_Capture.empty())
            {
                capture(*reference);
            }
            reference->Reports++;
            (reference->Vendor ? s_VendorDifferences : s_Differences).fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool CoherenceCheck::slotsDiffer(ThreadContext& context, Reference& reference, Address address)
    {
        const bil::StateLayout& layout = lift::guestLayout();
        auto* const actual = reinterpret_cast<std::byte*>(&context);
        const auto* const expected = reinterpret_cast<const std::byte*>(m_Expected.get());
        bool differs = false;
        // Every slot, whatever reads it next: the x87 registers tagged empty are bIL's too.
        // The flags no definition gave a value are the lowered block's own.
        const std::uint32_t undefinedStatus = m_Interpreter.undefinedStatus();
        for (std::uint32_t number = 0; number < layout.size(); number++)
        {
            const bil::Slot& slot = layout.slot(number);
            const std::uint32_t offset = slot.Home.Offset;
            // MXCSR's exception flags, which bIL does not keep: the host's stand.
            if (number == lift::slots::MXCSR)
            {
                std::uint32_t lowered = 0;
                std::uint32_t interpreted = 0;
                std::memcpy(&lowered, actual + offset, 4);
                std::memcpy(&interpreted, expected + offset, 4);
                constexpr std::uint32_t ExceptionFlags = 0x3F;
                if ((lowered & ~ExceptionFlags) == (interpreted & ~ExceptionFlags))
                {
                    continue;
                }
            }
            if (slot.DataType == bil::Type::I1)
            {
                const auto bit = static_cast<std::byte>(1u << slot.Home.Bit);
                if ((actual[offset] & bit) == (expected[offset] & bit))
                {
                    continue;
                }
                if (reference.Reports < ReportedRuns)
                {
                    m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X} → 0x{:08X}: {} lowered {} interpreted {}{}", m_Block, address, slot.Name, (actual[offset] & bit) != std::byte{ 0 } ? 1 : 0, (expected[offset] & bit) != std::byte{ 0 } ? 1 : 0, vendorOf(reference));
                }
                actual[offset] = (actual[offset] & ~bit) | (expected[offset] & bit);
                differs = true;
                continue;
            }
            const std::size_t size = (bil::bitWidth(slot.DataType) + 7) / 8;
            if (std::memcmp(actual + offset, expected + offset, size) == 0)
            {
                continue;
            }
            if (number == lift::slots::Status)
            {
                std::uint32_t lowered = 0;
                std::uint32_t interpreted = 0;
                std::memcpy(&lowered, actual + offset, 4);
                std::memcpy(&interpreted, expected + offset, 4);
                if (((lowered ^ interpreted) & ~undefinedStatus) == 0)
                {
                    continue;
                }
            }
            if (reference.Reports < ReportedRuns)
            {
                m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X} → 0x{:08X}: {} lowered {} interpreted {}{}", m_Block, address, slot.Name, hexOf({ actual + offset, size }), hexOf({ expected + offset, size }), vendorOf(reference));
            }
            std::memcpy(actual + offset, expected + offset, size);
            differs = true;
        }
        return differs;
    }

    void CoherenceCheck::noteAccessed()
    {
        // Each access as the bytes from At to End, merged where they overlap or touch.
        struct Span
        {
            std::uint64_t At;
            std::uint64_t End;
        };

        std::vector<Span> spans;
        spans.reserve(m_Journal.Loads.size() + m_Stored.size());
        for (const bil::MemoryJournal::Load& load : m_Journal.Loads)
        {
            spans.push_back({ .At = load.At, .End = std::uint64_t{ load.At } + load.Size });
        }
        for (const Stored& stored : m_Stored)
        {
            spans.push_back({ .At = stored.At, .End = std::uint64_t{ stored.At } + stored.Size });
        }
        m_Journal.Loads.clear();
        std::ranges::sort(spans, {}, &Span::At);
        m_Accessed.clear();
        std::optional<Span> merged;
        const auto flush = [&]
        {
            CapturedBlock::Bytes& bytes = m_Accessed.emplace_back(CapturedBlock::Bytes{ .At = static_cast<Address>(merged->At), .Data = {} });
            bytes.Data.resize(merged->End - merged->At);
            std::memcpy(bytes.Data.data(), toPointer<const void>(bytes.At), bytes.Data.size());
        };
        for (const Span& span : spans)
        {
            if (merged && span.At <= merged->End)
            {
                merged->End = std::max(merged->End, span.End);
                continue;
            }
            if (merged)
            {
                flush();
            }
            merged = span;
        }
        if (merged)
        {
            flush();
        }
    }

    void CoherenceCheck::capture(const Reference& reference)
    {
        if (!reference.Code)
        {
            return;
        }
        {
            const std::scoped_lock lock(s_CapturedMutex);
            if (!s_Captured.insert(fingerprint(*reference.Code)).second)
            {
                return;
            }
        }
        CapturedBlock block{ .Code = *reference.Code, .State = {}, .Memory = m_Accessed };
        const auto* const entry = reinterpret_cast<const std::byte*>(m_Entry.get());
        block.State.assign(entry, entry + sizeof(ThreadContext));
        const std::filesystem::path path = m_Capture / std::format("{:08X}-{:016X}.block", m_Block, fingerprint(*reference.Code));
        const Result<void> written = writeCapturedBlock(block, path);
        if (!written)
        {
            m_Environment.Diagnostics.print(LogCategory::Coherence, "capture: {}", written.error().Message);
            return;
        }
        m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X}: captured, {}", m_Block, path.string());
    }

    bool CoherenceCheck::memoryDiffers(Reference& reference, Address address)
    {
        bool differs = false;
        for (const Stored& stored : m_Stored)
        {
            auto* const actual = toPointer<std::byte>(stored.At);
            if (std::memcmp(actual, stored.After.data(), stored.Size) == 0)
            {
                continue;
            }
            if (reference.Reports < ReportedRuns)
            {
                m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X} → 0x{:08X}: [0x{:08X}] lowered {} interpreted {}{}", m_Block, address, stored.At, hexOf({ actual, stored.Size }), hexOf({ stored.After.data(), stored.Size }), vendorOf(reference));
            }
            std::memcpy(actual, stored.After.data(), stored.Size);
            GuestWrites::note(stored.At, stored.Size);
            differs = true;
        }
        return differs;
    }
}
