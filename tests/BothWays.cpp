#include "BothWays.hpp"

#include "Check.hpp"

#include "bil/Printer.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lower/Expansion.hpp"
#include "lower/Lowering.hpp"
#include "lower/RecordedExit.hpp"
#include "lower/amd64/Encoder.hpp"
#include "lower/amd64/Host.hpp"
#include "translate/BlockLinker.hpp"

#include <bjit/Memory.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <optional>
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

        // The first slot of guest state the two ways left different, as text, but for the
        // flags of EFLAGS no definition gave a value.
        std::optional<std::string> slotDifference(const bil::StateLayout& layout, const ThreadContext& interpreted, const ThreadContext& lowered, std::uint32_t undefinedStatus)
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
                if (number == lift::slots::Status && ((lowered.EFLAGS ^ interpreted.EFLAGS) & ~undefinedStatus) == 0)
                {
                    continue;
                }
                return std::format("{} lowered {} interpreted {}", slot.Name, hexOf({ actual + offset, size }), hexOf({ expected + offset, size }));
            }
            return std::nullopt;
        }
    }

    std::optional<BothWays::Edge> BothWays::makeEdge()
    {
        auto stubs = ExecutionStubTable::create(m_Runtime, GuestSpace::base(), &neverRuns, &neverRuns, EdgeFlags::Status);
        BJIT_CHECK(stubs);
        if (!stubs)
        {
            return std::nullopt;
        }
        return Edge{ .Stubs = *stubs, .Table = std::vector<std::uint64_t>(BlockLinker::IndirectEntries, reinterpret_cast<std::uint64_t>(stubs->missAddress())) };
    }

    BothWays::BothWays() :
        m_Edge(makeEdge())
    {
    }

    void BothWays::observe(std::function<Left()> left)
    {
        m_Left = std::move(left);
    }

    std::optional<std::string> BothWays::difference(const bil::Block& code, const ThreadContext& start, const FormTable& forms, std::optional<std::uint32_t> generic)
    {
        if (!m_Edge)
        {
            return "no execution stubs";
        }
        const auto prepared = bil::Interpreter::prepare(code);
        if (!prepared)
        {
            return std::format("the interpreter does not take the block: {}", prepared.error().Message);
        }
        Reference reference{ .State = start, .Observed = {}, .UndefinedStatus = 0 };
        const bil::BlockExit exit = m_Interpreter.run(*prepared, &reference.State);
        reference.UndefinedStatus = m_Interpreter.undefinedStatus();
        leaveAsRecorded(&reference.State, &exit);
        reference.Observed = m_Left ? m_Left() : Left{};
        // With every optimization, with those the process starts with, and with none but
        // forms, which the caller chooses by the table: what the others stand on. Each
        // of them off on its own is a mode of the whole suite's.
        if (std::optional<std::string> all = differenceFrom(reference, code, *prepared, start, forms, generic, AllLoweringOptimizations))
        {
            return "with every optimization: " + *all;
        }
        if (std::optional<std::string> usual = differenceFrom(reference, code, *prepared, start, forms, generic, DefaultLoweringOptimizations))
        {
            return usual;
        }
        constexpr auto Plain = static_cast<LoweringOptimizations>(LoweringOptimization::Forms);
        if (std::optional<std::string> plain = differenceFrom(reference, code, *prepared, start, forms, generic, Plain))
        {
            return "with forms alone: " + *plain;
        }
        return std::nullopt;
    }

    std::expected<BothWays::Run, std::string> BothWays::run(const bil::Block& code, const bil::PreparedBlock& prepared, const ThreadContext& start, const FormTable& forms, std::optional<std::uint32_t> generic, LoweringOptimizations optimizations)
    {
        const Edge& edge = *m_Edge;
        const ExecutionStubTable& stubs = edge.Stubs;
        const Marker marker{ .At = code.Start, .Next = code.Start, .Hooked = false, .Watched = false };
        // Expanded as the translator expands a block before it lowers it, and prepared
        // again where it is.
        const lower::Host& target = amd64::host(GuestSpace::base() != 0);
        const std::optional<bil::Block> expanded = lower::expand(code, target, loweringExpansion());
        std::optional<bil::PreparedBlock> reprepared;
        if (expanded)
        {
            auto again = bil::Interpreter::prepare(*expanded);
            if (!again)
            {
                return std::unexpected(std::format("the block, expanded, is not valid bIL: {}", again.error().Message));
            }
            reprepared = std::move(*again);
        }
        const auto lowering = lower::lower({ .Code = expanded ? *expanded : code, .Prepared = reprepared ? *reprepared : prepared, .Target = target }, std::span(&marker, 1), forms, amd64::encodable(optimizations, GuestSpace::base() != 0), m_Log, LoweringCheck::EveryStage, false);
        if (!lowering)
        {
            return std::unexpected(std::format("{}: {}", lowering.error().Stage, lowering.error().Reason));
        }
        if (generic && lowering->GenericForms != *generic)
        {
            std::string named;
            const bil::Block& lowered = expanded ? *expanded : code;
            for (std::uint32_t index = 0; index < lowering->Forms.size(); index++)
            {
                if (lowering->Forms[index] == &lower::GenericForm)
                {
                    named += std::format("\n  {}", bil::printOperation(lowered, index));
                }
            }
            return std::unexpected(std::format("{} operations by the generic form, not {}:{}", lowering->GenericForms, *generic, named));
        }
        asmjit::CodeHolder holder;
        holder.init(m_Runtime.environment());
        asmjit::x86::Assembler assembler(&holder);
        const auto with = [optimizations](LoweringOptimization optimization)
        {
            return (optimizations & static_cast<LoweringOptimizations>(optimization)) != 0;
        };
        // As the translator gives the encoder its environment, but for ReturnFlagsDead: a
        // block alone has no call's return after it.
        const amd64::EncodedSegment segment{ .Code = &*lowering, .Environment = { .LeaveStub = stubs.leaveAddress(), .LeaveStatusStub = stubs.leaveStatusAddress(), .ExitStub = stubs.exitAddress(), .ExitStatusStub = stubs.exitStatusAddress(), .HookStub = stubs.hookAddress(), .Based = GuestSpace::base() != 0, .StatusBytes = with(LoweringOptimization::Status), .Frames = with(LoweringOptimization::Frames) } };
        amd64::Encoding encoding;
        if (const std::optional<Failure> failure = amd64::encode(assembler, std::span(&segment, 1), encoding))
        {
            return std::unexpected(std::format("{}: {}", failure->Stage, failure->Reason));
        }
        void* host = nullptr;
        if (m_Runtime._add(&host, &holder) != asmjit::Error::kOk)
        {
            return std::unexpected("the block's code cannot be placed");
        }
        ThreadContext lowered = start;
        lowered.Target = reinterpret_cast<std::uint64_t>(host);
        // No block is in the table: an exit to a computed address leaves by the stubs'
        // miss code, with the address the guest goes on at.
        lowered.IndirectTable = reinterpret_cast<std::uint64_t>(edge.Table.data());
        lowered.IndirectMiss = reinterpret_cast<std::uint64_t>(stubs.missAddress());
        stubs.enter(lowered);
        m_Runtime._release(host);
        return Run{ .State = lowered, .Vendor = lowering->Vendor };
    }

    std::expected<BothWays::Run, std::string> BothWays::lowered(const bil::Block& code, const ThreadContext& start, const FormTable& forms)
    {
        if (!m_Edge)
        {
            return std::unexpected("no execution stubs");
        }
        const auto prepared = bil::Interpreter::prepare(code);
        if (!prepared)
        {
            return std::unexpected(std::format("the interpreter does not take the block: {}", prepared.error().Message));
        }
        return run(code, *prepared, start, forms, std::nullopt, DefaultLoweringOptimizations);
    }

    std::optional<std::string> BothWays::differenceFrom(const Reference& reference, const bil::Block& code, const bil::PreparedBlock& prepared, const ThreadContext& start, const FormTable& forms, std::optional<std::uint32_t> generic, LoweringOptimizations optimizations)
    {
        const ThreadContext& interpreted = reference.State;
        const Left& interpretedLeft = reference.Observed;
        const auto ran = run(code, prepared, start, forms, generic, optimizations);
        if (!ran)
        {
            return ran.error();
        }
        const ThreadContext& lowered = ran->State;
        const Left loweredLeft = m_Left ? m_Left() : Left{};

        if (std::optional<std::string> slot = slotDifference(*code.Layout, interpreted, lowered, reference.UndefinedStatus))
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
        if (loweredLeft.Memory != interpretedLeft.Memory)
        {
            const auto [lowering, interpreting] = std::ranges::mismatch(loweredLeft.Memory, interpretedLeft.Memory);
            if (lowering == loweredLeft.Memory.end() || interpreting == interpretedLeft.Memory.end())
            {
                return std::format("memory: {} bytes lowered, {} interpreted", loweredLeft.Memory.size(), interpretedLeft.Memory.size());
            }
            return std::format("memory at {:#x}: {:02X} lowered, {:02X} interpreted", lowering - loweredLeft.Memory.begin(), static_cast<std::uint32_t>(*lowering), static_cast<std::uint32_t>(*interpreting));
        }
        if (loweredLeft.Marked.size() != interpretedLeft.Marked.size())
        {
            return std::format("marks: {} pages lowered, {} interpreted", loweredLeft.Marked.size(), interpretedLeft.Marked.size());
        }
        // With the direct translator's marks, a store through the stack pointer leaves
        // none: a page only such stores wrote is the interpreter's alone.
        const bool unmarkedStack = (optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Marks)) != 0 && std::ranges::any_of(code.Operations, [](const bil::Operation& operation)
        {
            return operation.Code == bil::Opcode::Store && (operation.Auxiliary & bil::ThroughStackPointer) != 0;
        });
        for (std::size_t page = 0; page < loweredLeft.Marked.size(); page++)
        {
            const bool lowering = loweredLeft.Marked[page];
            const bool interpreting = interpretedLeft.Marked[page];
            if (lowering != interpreting && (lowering || !unmarkedStack))
            {
                return std::format("marks of page {}: {} lowered, {} interpreted", page, lowering, interpreting);
            }
        }
        return std::nullopt;
    }

    bool BothWays::agree(const bil::Block& code, const ThreadContext& start, const FormTable& forms, std::uint32_t generic)
    {
        return !difference(code, start, forms, generic).has_value();
    }
}
