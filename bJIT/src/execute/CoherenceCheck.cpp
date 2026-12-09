#include "execute/CoherenceCheck.hpp"

#include "execute/Dispatcher.hpp"
#include "execute/FaultHandler.hpp"
#include "lift/i386/GuestLayout.hpp"

#include <bjit/Execution.hpp>
#include <bjit/Log.hpp>

#include <atomic>
#include <csetjmp>
#include <cstring>
#include <format>
#include <span>
#include <string>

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

    std::uint64_t coherenceDifferences() noexcept
    {
        return s_Differences.load(std::memory_order_relaxed);
    }

    CoherenceCheck::CoherenceCheck(const ExecutionEnvironment& environment) :
        m_Environment(environment),
        m_Expected(std::make_unique<ThreadContext>())
    {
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
            reference = Reference{ .Checked = checked.HostStart, .Block = std::nullopt, .Runs = 0, .Reports = 0 };
            auto lifted = m_Environment.BlockTranslator.lift(address, false);
            if (lifted && *lifted && (*lifted)->Interpreted)
            {
                reference.Block = std::move(**lifted);
            }
        }
        const std::uint32_t run = reference.Runs++;
        if (!reference.Block || run >= FirstRuns)
        {
            return;
        }
        std::memcpy(static_cast<void*>(m_Expected.get()), &context, sizeof(ThreadContext));
        m_Expected->Service = ServiceRequest::None;
        bil::BlockExit exit;
        const bool left = interpret(reference.Block->Interpreted->Code, exit);
        m_Stored.clear();
        for (const bil::StoreJournal::Entry& entry : m_Journal.Entries)
        {
            Stored& stored = m_Stored.emplace_back(Stored{ .At = entry.At, .Size = entry.Size, .After = {} });
            std::memcpy(stored.After.data(), toPointer<const void>(entry.At), entry.Size);
        }
        m_Journal.undo();
        // What faults, stops or leaves work for the dispatcher is left to the block itself.
        if (!left || exit.Kind == bil::ExitKind::Stop || m_Expected->Service != ServiceRequest::None)
        {
            return;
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
        const bool slots = slotsDiffer(context, *reference, address);
        const bool memory = memoryDiffers(*reference, address);
        if (slots || memory)
        {
            reference->Reports++;
            s_Differences.fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool CoherenceCheck::slotsDiffer(ThreadContext& context, Reference& reference, Address address)
    {
        const bil::StateLayout& layout = lift::guestLayout();
        auto* const actual = reinterpret_cast<std::byte*>(&context);
        const auto* const expected = reinterpret_cast<const std::byte*>(m_Expected.get());
        bool differs = false;
        const auto [live, unseen] = m_FlagsLive.try_emplace(address, false);
        if (unseen)
        {
            live->second = m_Environment.BlockTranslator.flagsLiveAt(address);
        }
        // The x87 registers tagged empty in both, whose bits nothing reads as a value.
        const std::uint32_t tagsAt = layout.slot(lift::slots::FPUTags).Home.Offset;
        const auto valid = static_cast<std::uint8_t>(actual[tagsAt] | expected[tagsAt]);
        for (std::uint32_t number = 0; number < layout.size(); number++)
        {
            const bil::Slot& slot = layout.slot(number);
            const bool arithmeticFlag = number >= lift::slots::CF && number <= lift::slots::OF && number != lift::slots::DF;
            if (arithmeticFlag && !live->second)
            {
                continue;
            }
            if (number >= lift::slots::FPR && number < lift::slots::FPR + 8 && ((valid >> (number - lift::slots::FPR)) & 1) == 0)
            {
                continue;
            }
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
                    m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X} → 0x{:08X}: {} lowered {} interpreted {}", m_Block, address, slot.Name, (actual[offset] & bit) != std::byte{ 0 } ? 1 : 0, (expected[offset] & bit) != std::byte{ 0 } ? 1 : 0);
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
            if (reference.Reports < ReportedRuns)
            {
                m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X} → 0x{:08X}: {} lowered {} interpreted {}", m_Block, address, slot.Name, hexOf({ actual + offset, size }), hexOf({ expected + offset, size }));
            }
            std::memcpy(actual + offset, expected + offset, size);
            differs = true;
        }
        return differs;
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
                m_Environment.Diagnostics.print(LogCategory::Coherence, "0x{:08X} → 0x{:08X}: [0x{:08X}] lowered {} interpreted {}", m_Block, address, stored.At, hexOf({ actual, stored.Size }), hexOf({ stored.After.data(), stored.Size }));
            }
            std::memcpy(actual, stored.After.data(), stored.Size);
            GuestWrites::note(stored.At, stored.Size);
            differs = true;
        }
        return differs;
    }
}
