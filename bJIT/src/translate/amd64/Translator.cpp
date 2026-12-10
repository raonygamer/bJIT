#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "execute/ThreadContext.hpp"
#include "magnum/Counters.hpp"
#include "magnum/StackForwarding.hpp"
#include "support/Log.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/MarkPlan.hpp"
#include "translate/RuleContext.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/WatchTable.hpp"
#include "translate/amd64/BlockBuilder.hpp"
#include "translate/amd64/WriteMarks.hpp"
#include "xbe/ImageMapping.hpp"

#include <bjit/Execution.hpp>

#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <vector>

// The amd64 translation: a block's instructions decoded, taken by translation rules where
// one matches and planned by Magnum, then emitted by amd64translation::BlockBuilder, whose parts and
// amd64/Registers.hpp say where translated code keeps the guest's state.
namespace bjit
{
    namespace
    {
        using namespace asmjit;
        using namespace amd64translation;

        // The code before the block's own, IndirectEntrySize bytes long: the indirect entry,
        // which falls through to the block's code where R14D is entry, after the code that
        // leaves through the context's IndirectMiss where it is not. Returns the entry's
        // offset, or nothing where they do not fit, which no encoding should make. Where the
        // flags the block is entered with matter, the check leaves them as they are, at the
        // cost of a taken branch and of borrowing RCX meanwhile, in R13; elsewhere it
        // compares. Bytes not run are INT3.
        std::optional<std::size_t> emitIndirectEntry(x86::Assembler& assembler, Address entry, bool keepFlags)
        {
            const std::size_t start = assembler.offset();
            const x86::Mem missTarget = x86::qword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, IndirectMiss)));
            const auto padTo = [&](std::size_t offset)
            {
                if (assembler.offset() - start > offset)
                {
                    return false;
                }
                while (assembler.offset() - start < offset)
                {
                    assembler.embed_uint8(0xCC);
                }
                return true;
            };
            // The checks take the address as a 32-bit value, also where it would fit in eight
            // bits, as bound addresses at the top of the 4 GB do, so that they have one size.
            Label miss = assembler.new_label();
            assembler.bind(miss);
            std::size_t check = 0;
            if (keepFlags)
            {
                // MOV, LEA, JRCXZ and a short JMP, then the hit's MOV.
                constexpr std::size_t CheckSize = 3 + 7 + 2 + 2 + 3;
                assembler.mov(x86::rcx, x86::r13);
                assembler.jmp(missTarget);
                check = IndirectEntrySize - CheckSize;
                if (!padTo(check))
                {
                    return std::nullopt;
                }
                Label hit = assembler.new_label();
                assembler.mov(x86::r13, x86::rcx);
                // LEA ECX, [R14 + disp32]: ECX is zero where R14D is entry.
                static constexpr std::uint8_t Lea[] = { 0x41, 0x8D, 0x8E };
                assembler.embed(Lea, sizeof(Lea));
                assembler.embed_uint32(0u - entry);
                assembler.short_().jecxz(x86::rcx, hit);
                assembler.short_().jmp(miss);
                assembler.bind(hit);
                assembler.mov(x86::rcx, x86::r13);
            }
            else
            {
                // CMP and a short JNE.
                constexpr std::size_t CheckSize = 7 + 2;
                assembler.jmp(missTarget);
                check = IndirectEntrySize - CheckSize;
                if (!padTo(check))
                {
                    return std::nullopt;
                }
                // CMP R14D, imm32.
                static constexpr std::uint8_t Cmp[] = { 0x41, 0x81, 0xFE };
                assembler.embed(Cmp, sizeof(Cmp));
                assembler.embed_uint32(entry);
                assembler.short_().jne(miss);
            }
            if (assembler.offset() - start != IndirectEntrySize)
            {
                return std::nullopt;
            }
            return check;
        }

        // The block's instructions, decoded, reused by each thread's translations.
        thread_local std::vector<DecodedInstruction> s_Decoded;
    }

    Result<std::optional<TranslatedBlock>> Translator::translateCall(Address entry) const
    {
        CodeHolder code;
        code.init(m_Runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        x86::Assembler assembler(&code);
        // What is bound does not read the guest's flags, and the call stub keeps them.
        const std::optional<std::size_t> check = emitIndirectEntry(assembler, entry, false);
        if (!check)
        {
            return fail(ErrorCode::Unsupported, std::format("the indirect entry of the call at {:#x} does not fit", entry));
        }
        assembler.mov(x86::dword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, EIP))), entry);
        assembler.jmp(imm(m_CallStub));
        if (errors.Failed)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot encode the call at {:#x}: {}", entry, errors.Message));
        }
        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the call at {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = { { 0u, entry } }, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false };
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + *check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        m_Log.print(LogCategory::Translation, "call 0x{:08X} → {:#x}", entry, block.HostStart);
        return block;
    }

    Result<std::optional<TranslatedBlock>> Translator::translate(Address entry, const TranslationOptions& options) const
    {
        if (!options.Bypass && m_Bindings.contains(entry))
        {
            return translateCall(entry);
        }
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        std::vector<DecodedInstruction>& decoded = s_Decoded;
        const BlockEnd end = decode(entry, decoded);
        // The rules take their instructions before anything is planned, so that the plans
        // leave those to them.
        const RuleTable::Reading reading(m_Rules);
        std::vector<Ruling> rulings;
        if (!reading.rules().empty())
        {
            rulings = rule(decoded, reading.rules());
        }
        std::vector<StackForwarding::Action> plan;
        if (options.Optimize)
        {
            plan = StackForwarding::plan(decoded);
        }
        const std::vector<MarkPlan> marks = MarkPlan::plan(decoded);

        CodeHolder code;
        code.init(m_Runtime.environment());
        EncodingErrors errors;
        errors.Current = entry;
        code.set_error_handler(&errors);
        x86::Assembler assembler(&code);
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = options.Bypass };
        BlockBuilder builder(assembler, m_ExitStub, m_Based, m_Features, m_RecordSpans.load(std::memory_order_relaxed) ? &block.Spans : nullptr, block.ReturnChecks);
        const std::optional<std::size_t> check = emitIndirectEntry(assembler, entry, flagsLiveAtEntry(decoded));
        if (!check)
        {
            return fail(ErrorCode::Unsupported, std::format("the indirect entry of {:#x} does not fit", entry));
        }

        if (options.Counter)
        {
            // One more entry, without the flags: load, LEA and store.
            const x86::Mem counter = x86::dword_ptr(marks::Map, options.Counter->Displacement);
            assembler.mov(x86::r13d, counter);
            assembler.lea(x86::r13d, x86::ptr(x86::r13, 1));
            assembler.mov(counter, x86::r13d);
            block.CounterSlot = options.Counter->Slot;
        }
        // A five-byte no-op, which a hook's jump replaces whole.
        static constexpr std::uint8_t s_PatchPoint[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
        const auto begin = [&](Address address, bool watched, std::optional<Address> hookedNext)
        {
            errors.Current = address;
            const auto offset = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
            block.Instructions.emplace_back(offset, address);
            if (hookedNext)
            {
                // To the hook stub, with where the hooks are and where to come back; stores and
                // LEA leave the flags alone.
                Label resume = assembler.new_label();
                assembler.mov(x86::dword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, EIP))), address);
                assembler.mov(x86::dword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, HookNext))), *hookedNext);
                assembler.lea(x86::r14, x86::ptr(resume));
                assembler.mov(x86::qword_ptr(ContextRegister, static_cast<std::int32_t>(offsetof(ThreadContext, HookResume))), x86::r14);
                assembler.jmp(imm(m_HookStub));
                assembler.bind(resume);
            }
            if (watched)
            {
                block.PatchPoints.emplace_back(static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize), address);
                assembler.embed(s_PatchPoint, sizeof(s_PatchPoint));
            }
        };
        bool ended = false;
        auto ruling = rulings.begin();
        for (std::uint32_t index = 0; index < decoded.size() && !ended; index++)
        {
            const DecodedInstruction& instruction = decoded[index];
            const std::optional<Address> hookedNext = instruction.Hooked ? std::optional<Address>(instruction.Address + instruction.Instruction.length) : std::nullopt;
            begin(instruction.Address, instruction.Watched, hookedNext);
            if (ruling != rulings.end() && ruling->Index == index)
            {
                // The rule's translation, or else its instructions as they are.
                const RuleContext context(decoded, index, m_Based, *this);
                const std::uint32_t count = ruling->Count;
                const std::optional<Outcome> outcome = builder.ruled(*ruling->Rule, context, decoded, index, count);
                ++ruling;
                if (outcome)
                {
                    ended = *outcome == Outcome::EndBlock;
                    index += count - 1;
                    continue;
                }
            }
            const StackForwarding::Action* rewrite = plan.empty() ? nullptr : &plan[index];
            const bool flagsLiveAfter = instruction.Instruction.meta.category == ZYDIS_CATEGORY_CALL && flagsLiveAtEntry(std::span(decoded).subspan(index + 1));
            ended = builder.translate(instruction.Instruction, instruction.Operands.data(), instruction.Address, index, rewrite, marks[index], flagsLiveAfter) == Outcome::EndBlock;
        }
        if (!ended)
        {
            if (end.Undecodable)
            {
                begin(end.Address, m_Watches.contains(end.Address), std::nullopt);
                builder.stop(StopReason::UndecodableInstruction, end.Address);
            }
            else
            {
                builder.linkableExit(end.Address);
            }
        }
        builder.finish();
        if (errors.Failed)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot encode the translation of {:#x}: {}", errors.At, errors.Message));
        }

        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the translation of {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + *check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        const std::uint64_t stashed = builder.stashedStores();
        const std::uint64_t rebuilt = builder.rebuiltLoads();
        if (options.Again)
        {
            m_Log.print(LogCategory::Optimization, "retranslated 0x{:08X} → {:#x}, {} instructions, {} bytes, stores stashed {}, loads rebuilt {}", entry, block.HostStart, block.Instructions.size(), block.HostSize, stashed, rebuilt);
        }
        else
        {
            m_Log.print(LogCategory::Translation, "0x{:08X} → {:#x}, {} instructions, {} bytes", entry, block.HostStart, block.Instructions.size(), block.HostSize);
            if (stashed != 0 || rebuilt != 0)
            {
                m_Log.print(LogCategory::Optimization, "inline 0x{:08X}, stores stashed {}, loads rebuilt {}", entry, stashed, rebuilt);
            }
        }
        if (stashed != 0 || rebuilt != 0)
        {
            magnum::countRewrites(stashed, rebuilt);
        }
        dump(block, decoded, reinterpret_cast<std::uintptr_t>(host), code.code_size(), options.Again);
        return block;
    }

}
