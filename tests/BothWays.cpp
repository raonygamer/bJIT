#include "BothWays.hpp"

#include "Check.hpp"

#include "lift/i386/GuestLayout.hpp"
#include "lower/Lowering.hpp"
#include "lower/RecordedExit.hpp"
#include "lower/amd64/Encoder.hpp"
#include "lower/amd64/Host.hpp"
#include "translate/BlockLinker.hpp"

#include <bjit/Memory.hpp>

#include <cstring>
#include <format>
#include <span>
#include <utility>

namespace bjit::tests
{
    namespace
    {
        using namespace lower;

        std::uint32_t neverRuns(ThreadContext*)
        {
            return 0;
        }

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

        // The first slot of guest state the two ways left different, as text.
        std::optional<std::string> slotDifference(const bil::StateLayout& layout, const ThreadContext& interpreted, const ThreadContext& lowered)
        {
            const auto* const expected = reinterpret_cast<const std::byte*>(&interpreted);
            const auto* const actual = reinterpret_cast<const std::byte*>(&lowered);
            for (std::uint32_t number = 0; number < layout.size(); number++)
            {
                const bil::Slot& slot = layout.slot(number);
                const std::uint32_t offset = slot.Home.Offset;
                if (slot.DataType == bil::Type::I1)
                {
                    const auto bit = static_cast<std::byte>(1u << slot.Home.Bit);
                    if ((actual[offset] & bit) != (expected[offset] & bit))
                    {
                        return std::format("{} lowered {} interpreted {}", slot.Name, (actual[offset] & bit) != std::byte{ 0 } ? 1 : 0, (expected[offset] & bit) != std::byte{ 0 } ? 1 : 0);
                    }
                    continue;
                }
                const std::size_t size = (bil::bitWidth(slot.DataType) + 7) / 8;
                if (std::memcmp(actual + offset, expected + offset, size) == 0)
                {
                    continue;
                }
                // MXCSR's exception flags, which bIL does not keep: the host's stand.
                if (number == lift::slots::MXCSR)
                {
                    constexpr std::uint32_t ExceptionFlags = 0x3F;
                    if ((lowered.MXCSR & ~ExceptionFlags) == (interpreted.MXCSR & ~ExceptionFlags))
                    {
                        continue;
                    }
                }
                return std::format("{} lowered {} interpreted {}", slot.Name, hexOf({ actual + offset, size }), hexOf({ expected + offset, size }));
            }
            return std::nullopt;
        }
    }

    BothWays::BothWays()
    {
        auto stubs = ExecutionStubTable::create(m_Runtime, GuestSpace::base(), &neverRuns, &neverRuns, EdgeFlags::Context);
        BJIT_CHECK(stubs);
        if (stubs)
        {
            m_Stubs.emplace(*stubs);
            m_Table.assign(BlockLinker::IndirectEntries, reinterpret_cast<std::uint64_t>(m_Stubs->missAddress()));
        }
    }

    void BothWays::observe(std::function<std::vector<std::byte>()> left)
    {
        m_Left = std::move(left);
    }

    std::optional<std::string> BothWays::difference(const bil::Block& code, const ThreadContext& start, const FormTable& forms, std::optional<std::uint32_t> generic)
    {
        if (!m_Stubs)
        {
            return "no execution stubs";
        }
        const auto prepared = bil::Interpreter::prepare(code);
        if (!prepared)
        {
            return std::format("the interpreter does not take the block: {}", prepared.error().Message);
        }
        Reference reference{ .State = start, .Left = {} };
        const bil::BlockExit exit = m_Interpreter.run(*prepared, &reference.State);
        leaveAsRecorded(&reference.State, &exit);
        reference.Left = m_Left ? m_Left() : std::vector<std::byte>();
        // With every optimization but forms, which the caller chooses by the table, and
        // with each of them off: what the others stand on.
        if (std::optional<std::string> all = differenceFrom(reference, code, *prepared, start, forms, generic, AllLoweringOptimizations))
        {
            return all;
        }
        constexpr LoweringOptimizations PlainFlags = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Flags);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainFlags))
        {
            return "without flags: " + *plain;
        }
        constexpr LoweringOptimizations PlainDemand = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Demand);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainDemand))
        {
            return "without demand: " + *plain;
        }
        constexpr LoweringOptimizations PlainSchedule = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Schedule);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainSchedule))
        {
            return "without schedule: " + *plain;
        }
        constexpr LoweringOptimizations PlainHomes = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Homes);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainHomes))
        {
            return "without homes: " + *plain;
        }
        constexpr LoweringOptimizations PlainRegisters = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Registers);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainRegisters))
        {
            return "without registers: " + *plain;
        }
        constexpr LoweringOptimizations PlainTransitions = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Transitions);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainTransitions))
        {
            return "without transitions: " + *plain;
        }
        constexpr LoweringOptimizations PlainWrites = AllLoweringOptimizations & ~static_cast<LoweringOptimizations>(LoweringOptimization::Writes);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, PlainWrites))
        {
            return "without writes: " + *plain;
        }
        return std::nullopt;
    }

    std::optional<std::string> BothWays::differenceFrom(const Reference& reference, const bil::Block& code, const bil::PreparedBlock& prepared, const ThreadContext& start, const FormTable& forms, std::optional<std::uint32_t> generic, LoweringOptimizations optimizations)
    {
        const ThreadContext& interpreted = reference.State;
        const std::vector<std::byte>& interpretedLeft = reference.Left;
        const Marker marker{ .At = code.Start, .Next = code.Start, .Hooked = false, .Watched = false };
        const auto lowering = lower::lower({ .Code = code, .Prepared = prepared, .Target = amd64::host() }, std::span(&marker, 1), forms, optimizations, m_Log, false);
        if (!lowering)
        {
            return std::format("{}: {}", lowering.error().Stage, lowering.error().Reason);
        }
        if (generic && lowering->GenericForms != *generic)
        {
            return std::format("{} operations by the generic form, not {}", lowering->GenericForms, *generic);
        }
        asmjit::CodeHolder holder;
        holder.init(m_Runtime.environment());
        asmjit::x86::Assembler assembler(&holder);
        const auto encoding = amd64::encode(assembler, *lowering, { .LeaveStub = m_Stubs->leaveAddress(), .ExitStub = m_Stubs->exitAddress(), .HookStub = m_Stubs->hookAddress(), .Based = GuestSpace::base() != 0 });
        if (!encoding)
        {
            return std::format("{}: {}", encoding.error().Stage, encoding.error().Reason);
        }
        void* host = nullptr;
        if (m_Runtime._add(&host, &holder) != asmjit::Error::kOk)
        {
            return "the block's code cannot be placed";
        }
        ThreadContext lowered = start;
        lowered.Target = reinterpret_cast<std::uint64_t>(host);
        // No block is in the table: an exit to a computed address leaves by the stubs'
        // miss code, with the address the guest goes on at.
        lowered.IndirectTable = reinterpret_cast<std::uint64_t>(m_Table.data());
        lowered.IndirectMiss = reinterpret_cast<std::uint64_t>(m_Stubs->missAddress());
        m_Stubs->enter(lowered);
        m_Runtime._release(host);
        const std::vector<std::byte> loweredLeft = m_Left ? m_Left() : std::vector<std::byte>();

        if (std::optional<std::string> slot = slotDifference(*code.Layout, interpreted, lowered))
        {
            return slot;
        }
        if (lowered.EIP != interpreted.EIP)
        {
            return std::format("EIP lowered {:08X} interpreted {:08X}", lowered.EIP, interpreted.EIP);
        }
        if (lowered.Stop != interpreted.Stop || lowered.Fault != interpreted.Fault || lowered.FaultAddress != interpreted.FaultAddress)
        {
            return std::format("stop lowered {} fault {} at {:08X}, interpreted {} fault {} at {:08X}", static_cast<std::uint32_t>(lowered.Stop), static_cast<std::uint32_t>(lowered.Fault), lowered.FaultAddress, static_cast<std::uint32_t>(interpreted.Stop), static_cast<std::uint32_t>(interpreted.Fault), interpreted.FaultAddress);
        }
        if (loweredLeft != interpretedLeft)
        {
            return "what the block left besides its state";
        }
        return std::nullopt;
    }

    bool BothWays::agree(const bil::Block& code, const ThreadContext& start, const FormTable& forms, std::uint32_t generic)
    {
        return !difference(code, start, forms, generic).has_value();
    }
}
