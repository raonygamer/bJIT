#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "execute/ThreadContext.hpp"
#include "support/Log.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleTable.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/WatchTable.hpp"
#include "translate/aarch64/BlockBuilder.hpp"
#include "xbe/ImageMapping.hpp"

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <vector>

// The aarch64 translation of a block: see aarch64/BlockBuilder.hpp.
namespace bjit
{
    namespace
    {
        using namespace asmjit;
        using namespace aarch64regs;
        using namespace aarch64translation;

        // The block's instructions, decoded, reused by each thread's translations.
        thread_local std::vector<DecodedInstruction> s_Decoded;

    }

    Result<std::optional<TranslatedBlock>> Translator::translateCall(Address entry) const
    {
        CodeHolder code;
        code.init(m_Runtime.environment());
        a64::Assembler assembler(&code);
        const std::size_t check = emitIndirectEntry(assembler, entry);
        assembler.mov(a64::w16, entry);
        assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
        branchToStub(assembler, offsetof(ThreadContext, CallStub));
        void* host = nullptr;
        if (asmjit::Error error = m_Runtime._add(&host, &code); error != asmjit::Error::kOk)
        {
            return fail(ErrorCode::OutOfMemory, std::format("cannot place the call at {:#x}: AsmJit error {}", entry, std::uint32_t(error)));
        }
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = { { 0u, entry } }, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = false, .Interpreted = {}, .Operations = {}, .Lowered = false, .Accesses = {}, .Probes = {}, .Decided = {}, .Vendor = false, .Assumed = {} };
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + check;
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
        const std::vector<ZydisAccessedFlagsMask> live = flagsLiveAfter(decoded);
        // Translation rules are amd64 code; this host translates without them.
        static_cast<void>(m_Rules);

        CodeHolder code;
        code.init(m_Runtime.environment());
        EncodingErrors errors;
        code.set_error_handler(&errors);
        a64::Assembler assembler(&code);
        TranslatedBlock block{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = options.Bypass, .Interpreted = {}, .Operations = {}, .Lowered = false, .Accesses = {}, .Probes = {}, .Decided = {}, .Vendor = false, .Assumed = {} };
        BlockBuilder builder(assembler, m_Features, m_RecordSpans.load(std::memory_order_relaxed) ? &block.Spans : nullptr);
        const std::size_t check = emitIndirectEntry(assembler, entry);

        const auto begin = [&](Address address, bool watched, std::optional<Address> hookedNext)
        {
            const auto offset = static_cast<std::uint32_t>(assembler.offset() - IndirectEntrySize);
            block.Instructions.emplace_back(offset, address);
            if (hookedNext || watched)
            {
                // Host code may read the flags there.
                builder.canonicalize();
            }
            if (hookedNext)
            {
                // To the hook stub, with where the hooks are and where to come back.
                Label resume = assembler.new_label();
                assembler.mov(a64::w16, address);
                assembler.str(a64::w16, contextField(offsetof(ThreadContext, EIP)));
                assembler.mov(a64::w16, *hookedNext);
                assembler.str(a64::w16, contextField(offsetof(ThreadContext, HookNext)));
                assembler.adr(a64::x16, resume);
                assembler.str(a64::x16, contextField(offsetof(ThreadContext, HookResume)));
                branchToStub(assembler, offsetof(ThreadContext, HookStub));
                assembler.bind(resume);
            }
            if (watched)
            {
                assembler.embed_uint32(Nop);
                block.PatchPoints.emplace_back(offset, address);
            }
        };
        bool ended = false;
        for (std::uint32_t index = 0; index < decoded.size() && !ended; index++)
        {
            const DecodedInstruction& instruction = decoded[index];
            const std::optional<Address> hookedNext = instruction.Hooked ? std::optional<Address>(instruction.next()) : std::nullopt;
            errors.Current = instruction.Address;
            begin(instruction.Address, instruction.Watched, hookedNext);
            ended = builder.translate(instruction, live[index]) == Outcome::EndBlock;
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
        // Linkable jumps' literals are placed 8-aligned from the block's start.
        if (reinterpret_cast<std::uintptr_t>(host) % 8 != 0)
        {
            m_Runtime.release(host);
            return fail(ErrorCode::Unsupported, std::format("the translation of {:#x} is not 8-aligned", entry));
        }
        for (const Label& label : builder.returnChecks())
        {
            block.ReturnChecks.push_back({ static_cast<std::uint32_t>(code.label_offset_from_base(label) - IndirectEntrySize), Nowhere });
        }
        block.HostStart = reinterpret_cast<std::uintptr_t>(host) + IndirectEntrySize;
        block.IndirectStart = reinterpret_cast<std::uintptr_t>(host) + check;
        block.HostSize = code.code_size() - IndirectEntrySize;
        m_Log.print(LogCategory::Translation, "0x{:08X} → {:#x}, {} instructions, {} bytes", entry, block.HostStart, block.Instructions.size(), block.HostSize);
        dump(block, decoded, {}, {}, reinterpret_cast<std::uintptr_t>(host), code.code_size(), options.Again);
        return block;
    }

    Result<std::optional<TranslatedBlock>> Translator::lower(Address entry, bool, SurveyedLowering*, std::optional<X87State>) const
    {
        return fail(ErrorCode::Unsupported, std::format("cannot lower the block at {:#x}: aarch64 has no lowering", entry));
    }
}
