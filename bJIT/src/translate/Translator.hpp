#pragma once

#include "magnum/EntryCounts.hpp"
#include "translate/CodeCache.hpp"
#include "translate/DecodedInstruction.hpp"

#include <bjit/Error.hpp>

#include <Zydis/Zydis.h>
#include <asmjit/core.h>

#include <atomic>
#include <optional>
#include <string>
#include <vector>

namespace bjit
{
    class BindingTable;
    class InstructionHookTable;
    class ImageMapping;
    class WatchTable;
    class Log;

    // How a block is translated.
    struct TranslationOptions
    {
        // With Magnum's rewrites.
        bool Optimize = false;
        // Again, for Magnum, in place of a translation that ran: told of as re-jitted.
        bool Again = false;
        // Counting its entries there, for Magnum to find it hot.
        std::optional<magnum::EntryCounter> Counter;
        // The title's own code at a bound address, in place of the call to what is bound.
        bool Bypass = false;
    };

    // Translates blocks of the title's i386 code into x86-64 code with i386 semantics.
    //
    // Translated code keeps the title's registers in the host's 32-bit registers, but for
    // ESP, which is in R9. 32-bit operations zero-extend, and stack operations move 4
    // bytes. R15 holds the ThreadContext; R10 and R8 are what stores mark the pages they
    // write with, see WriteMarks.hpp; R11, R13, R14 and XMM8 to XMM11 are scratch, and
    // XMM12 to XMM15 hold Magnum's stashes within a block. RSP is the host's: a title
    // call is a host call too, and a return a host return, see ExecutionStubs.
    //
    // With identity addressing, memory operands use 32-bit address size, and R12 is scratch
    // too. With based addressing, R12 holds the title's base, R9 is the title's ESP plus the
    // base, and memory operands add the base to the title's 32-bit address: see rebase.
    //
    // A block ends at a control transfer: a direct one
    // leaves through a jump that BlockLinker links to the next block, an indirect one looks
    // its target up in BlockLinker's table. A block also ends before a bound address, so
    // that reaching it goes through the dispatcher. A block that counts its entries starts
    // by adding one to its counter, through R13, before its first instruction. A watched instruction's translation starts
    // with a patch point; see Recompiler::watchInstruction. A hooked instruction's starts by
    // storing its address in EIP, the next one's in HookNext and where it goes on in
    // HookResume, through R14, and jumping to the hook stub; see HookManager.
    //
    // Thread-safe: each translation assembles independently, and the runtime's allocator
    // serializes placement.
    class Translator
    {
    public:
        // based translates for based title addressing; see ExecutionStubs.
        // Hooked instructions' translations go to hookStub first; see ExecutionStubs.
        Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const ImageMapping& mapping, const BindingTable& bindings, const WatchTable& watches, const InstructionHookTable& instructionHooks, const Log& log, void* exitStub, void* hookStub, void* callStub, bool based);

        // Translates the block at entry; empty when entry is not loaded title code.
        Result<std::optional<TranslatedBlock>> translate(Address entry, const TranslationOptions& options) const;

        // Frees the code of a block that was never published to the cache.
        void discard(std::uintptr_t hostStart) const noexcept;

        // The instruction at address, disassembled, or empty when it is not readable.
        std::string describe(Address address) const;

        // Records the spans of translations from now on, for a code map.
        void recordSpans() noexcept
        {
            m_RecordSpans.store(true, std::memory_order_relaxed);
        }

    private:
        // Where decoding stopped: the address the block goes on at, or the undecodable
        // instruction there.
        struct BlockEnd
        {
            bjit::Address Address;
            bool Undecodable;
        };

        // The translation of a bound address: on to the call stub, which runs what is bound
        // there and returns as the title function would; see ExecutionStubs.
        Result<std::optional<TranslatedBlock>> translateCall(Address entry) const;

        // Decodes the block at entry, up to the first instruction that always ends it.
        BlockEnd decode(Address entry, std::vector<DecodedInstruction>& decoded) const;

        const ZydisDecoder& m_Decoder;
        asmjit::JitRuntime& m_Runtime;
        const ImageMapping& m_Mapping;
        const BindingTable& m_Bindings;
        const WatchTable& m_Watches;
        const InstructionHookTable& m_InstructionHooks;
        const Log& m_Log;
        void* m_ExitStub;
        void* m_HookStub;
        void* m_CallStub;
        bool m_Based;
        // Whether the host has BMI2's SHRX, which marks writes without touching the flags.
        bool m_Shrx;
        ZydisFormatter m_Formatter{};
        std::atomic<bool> m_RecordSpans = false;
    };
}
