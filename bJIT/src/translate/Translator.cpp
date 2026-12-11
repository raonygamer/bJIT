#include "translate/Translator.hpp"

#include "bil/Interpreter.hpp"
#include "bil/Printer.hpp"
#include "execute/BindingTable.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/Lifter.hpp"
#include "magnum/BlockPass.hpp"
#include "support/Log.hpp"
#include "support/Throughput.hpp"
#include "translate/BlockLinker.hpp"
#include "translate/InstructionHookTable.hpp"
#include "translate/RuleContext.hpp"
#include "translate/RuleTable.hpp"
#include "translate/TranslationDump.hpp"
#include "translate/WatchTable.hpp"

#include "xbe/ImageMapping.hpp"
#include <bjit/Execution.hpp>
#include <bjit/Memory.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <utility>
#include <vector>

// What translation does whatever the host: decoding blocks and following the flags through
// them. Emitting their code is the host's: amd64/Translator.cpp or aarch64/Translator.cpp.
namespace bjit
{
    namespace
    {
        constexpr std::uint32_t s_MaxBlockInstructions = 64;
        // How many calls deep the flags are followed before they are taken to matter.
        constexpr std::uint32_t MaxFollowedCalls = 3;

        // The first blocks of the functions the flags are followed into, one for each call
        // deep.
        thread_local std::array<std::vector<DecodedInstruction>, MaxFollowedCalls> s_Callees;

        // How many instructions of block from index rule may translate, as it asked for
        // count: zero where count breaks TranslationRule::match's terms.
        std::uint32_t ruledCount(std::span<const DecodedInstruction> block, std::uint32_t index, std::uint32_t count)
        {
            if (count == 0 || count > block.size() - index)
            {
                return 0;
            }
            for (std::uint32_t i = index; i < index + count; i++)
            {
                const DecodedInstruction& decoded = block[i];
                if ((i != index && decoded.barrier()) || decoded.Instruction.meta.category == ZYDIS_CATEGORY_CALL || (i + 1 != index + count && endsBlock(decoded.Instruction)))
                {
                    return 0;
                }
            }
            return count;
        }
    }

    Translator::Translator(const ZydisDecoder& decoder, asmjit::JitRuntime& runtime, const ImageMapping& mapping, const BindingTable& bindings, const WatchTable& watches, const InstructionHookTable& instructionHooks, const RuleTable& rules, const Log& log, void* exitStub, void* exitStatusStub, void* hookStub, void* callStub, void* leaveStub, void* leaveStatusStub, bool based, LoweringOptimizations optimizations, LoweringExpansion expansion, LoweringCheck check) :
        m_Decoder(decoder),
        m_Runtime(runtime),
        m_Mapping(mapping),
        m_Bindings(bindings),
        m_Watches(watches),
        m_InstructionHooks(instructionHooks),
        m_Rules(rules),
        m_Log(log),
        m_ExitStub(exitStub),
        m_ExitStatusStub(exitStatusStub),
        m_HookStub(hookStub),
        m_CallStub(callStub),
        m_LeaveStub(leaveStub),
        m_LeaveStatusStub(leaveStatusStub),
        m_Based(based),
        m_Optimizations(optimizations),
        m_Expansion(expansion),
        m_Check(check),
        m_Features(HostFeatures::detect())
    {
        ZydisFormatterInit(&m_Formatter, ZYDIS_FORMATTER_STYLE_INTEL);
    }

    Translator::BlockEnd Translator::decode(Address entry, std::vector<DecodedInstruction>& decoded, bool hookedFirst) const
    {
        decoded.clear();
        Address address = entry;
        for (std::uint32_t count = 0;; count++)
        {
            const std::size_t readable = m_Mapping.readableBytes(address);
            if (count == s_MaxBlockInstructions || readable == 0 || (count != 0 && (m_Bindings.contains(address) || (hookedFirst && m_InstructionHooks.contains(address)))))
            {
                return { address, false };
            }
            DecodedInstruction& instruction = decoded.emplace_back();
            instruction.Address = address;
            instruction.Watched = m_Watches.contains(address);
            instruction.Hooked = m_InstructionHooks.contains(address);
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction.Instruction, instruction.Operands.data())))
            {
                decoded.pop_back();
                return { address, true };
            }
            address += instruction.Instruction.length;
            // A call's return lands back in the block, see BlockBuilder::call.
            if (endsBlock(instruction.Instruction) && instruction.Instruction.meta.category != ZYDIS_CATEGORY_CALL)
            {
                return { address, false };
            }
        }
    }

    void Translator::dump(const TranslatedBlock& block, std::span<const DecodedInstruction> instructions, std::vector<DumpedSegment> segments, std::vector<DumpedStage> stages, std::uintptr_t codeStart, std::size_t codeSize, bool again) const
    {
        TranslationDump* dump = m_Dump.load(std::memory_order_acquire);
        if (!dump)
        {
            return;
        }
        DumpedBlock dumped{ .Entry = block.Entry, .CodeStart = codeStart, .HostStart = block.HostStart, .Code = {}, .Instructions = block.Instructions, .Spans = block.Spans, .Guest = {}, .Segments = std::move(segments), .Stages = std::move(stages), .Interpreted = block.Interpreted.has_value(), .Again = again };
        const auto* code = reinterpret_cast<const std::uint8_t*>(codeStart);
        dumped.Code.assign(code, code + codeSize);
        dumped.Guest.reserve(instructions.size());
        for (const DecodedInstruction& instruction : instructions)
        {
            DumpedInstruction& guest = dumped.Guest.emplace_back();
            guest.Address = instruction.Address;
            guest.Length = instruction.Instruction.length;
            std::copy_n(toPointer<const std::uint8_t>(instruction.Address), guest.Length, guest.Bytes.begin());
        }
        dump->submit(std::move(dumped));
    }

    void Translator::dumpLink(std::uintptr_t jump, const TranslatedBlock& target, bool linked) const
    {
        if (TranslationDump* dump = m_Dump.load(std::memory_order_acquire))
        {
            dump->submit(DumpedLink{ .Jump = jump, .Target = target.Entry, .TargetHostStart = target.HostStart, .Linked = linked });
        }
    }

    bool Translator::flagsLiveAt(Address entry) const
    {
        // What is bound is the kernel's or the host's, which reads none of the guest's
        // flags, and which the guest, as on the console, cannot count on to keep them.
        if (m_Bindings.contains(entry))
        {
            return false;
        }
        thread_local std::vector<DecodedInstruction> s_Block;
        static_cast<void>(decode(entry, s_Block));
        return flagsLiveAtEntry(s_Block);
    }

    std::optional<Address> Translator::flagsWrittenFrom(Address entry) const
    {
        if (m_Bindings.contains(entry))
        {
            return std::nullopt;
        }
        // The block's instructions as decode has them, one at a time, up to the first
        // that tells: without their operands, which the flags they access are not of.
        ZydisAccessedFlagsMask written = 0;
        Address address = entry;
        for (std::uint32_t count = 0;; count++)
        {
            const std::size_t readable = m_Mapping.readableBytes(address);
            if (count == s_MaxBlockInstructions || readable == 0 || (count != 0 && m_Bindings.contains(address)))
            {
                return std::nullopt;
            }
            ZydisDecodedInstruction instruction;
            if (m_Watches.contains(address) || m_InstructionHooks.contains(address) || !ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&m_Decoder, nullptr, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction)))
            {
                return std::nullopt;
            }
            const ZydisAccessedFlags* flags = instruction.cpu_flags;
            if (flags == nullptr || (flags->tested & ArithmeticFlags & ~written) != 0 || instruction.meta.category == ZYDIS_CATEGORY_CALL)
            {
                return std::nullopt;
            }
            written |= (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) & ArithmeticFlags;
            address += instruction.length;
            if (written == ArithmeticFlags)
            {
                return address;
            }
            if (endsBlock(instruction))
            {
                return std::nullopt;
            }
        }
    }

    bool Translator::flagsLiveAtEntry(std::span<const DecodedInstruction> block) const
    {
        ZydisAccessedFlagsMask written = 0;
        return followFlags(block, written, 0).value_or(true);
    }

    std::optional<bool> Translator::followFlags(std::span<const DecodedInstruction> block, ZydisAccessedFlagsMask& written, std::uint32_t depth) const
    {
        for (const DecodedInstruction& decoded : block)
        {
            const ZydisAccessedFlags* flags = decoded.Instruction.cpu_flags;
            if (decoded.barrier() || flags == nullptr || (flags->tested & ArithmeticFlags & ~written) != 0)
            {
                return true;
            }
            if (decoded.Instruction.meta.category == ZYDIS_CATEGORY_CALL)
            {
                ZyanU64 target = 0;
                const ZydisDecodedOperand& called = decoded.Operands[0];
                // A call through the kernel thunk table calls what its slot is bound to.
                if (called.type == ZYDIS_OPERAND_TYPE_MEMORY && called.mem.base == ZYDIS_REGISTER_NONE && called.mem.index == ZYDIS_REGISTER_NONE && called.mem.segment == ZYDIS_REGISTER_DS && m_Mapping.isKernelImportSlot(static_cast<Address>(called.mem.disp.value)))
                {
                    if (m_Bindings.contains(load<std::uint32_t>(static_cast<Address>(called.mem.disp.value))))
                    {
                        continue;
                    }
                    return true;
                }
                if (called.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.Instruction, &called, decoded.Address, &target)))
                {
                    return true;
                }
                // A call to the next instruction only pushes its address, and what is bound
                // returns with the flags it was called with; past either, the caller's own
                // code goes on.
                const Address next = decoded.Address + decoded.Instruction.length;
                if (target == next || m_Bindings.contains(static_cast<Address>(target)))
                {
                    continue;
                }
                if (depth == MaxFollowedCalls)
                {
                    return true;
                }
                std::vector<DecodedInstruction>& callee = s_Callees[depth];
                static_cast<void>(decode(static_cast<Address>(target), callee));
                if (const std::optional<bool> live = followFlags(callee, written, depth + 1))
                {
                    return live;
                }
                // Past a function that may not have written the flags, only where it
                // returns from its first block does the caller's code go on with them.
                if (callee.empty() || callee.back().Instruction.meta.category != ZYDIS_CATEGORY_RET)
                {
                    return true;
                }
                continue;
            }
            written |= (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) & ArithmeticFlags;
            if (written == ArithmeticFlags)
            {
                return false;
            }
        }
        return std::nullopt;
    }

    Result<Translator::LiftedBlock> Translator::liftBlock(Address entry, std::vector<DecodedInstruction>& decoded, bool hookedFirst, magnum::StackOperations stack) const
    {
        {
            const Throughput::Stages stages(TranslationStage::Decode);
            static_cast<void>(decode(entry, decoded, hookedFirst));
        }
        return liftDecoded(entry, decoded, stack);
    }

    void Translator::unspecifyExitFlags(LiftedBlock& lifted) const
    {
        std::vector<bil::Operation>& operations = lifted.Code.Operations;
        if (operations.empty())
        {
            return;
        }
        const bil::Operation last = operations.back();
        // Where the terminator goes on: a known address each, or none known.
        std::array<Address, 2> targets{};
        std::size_t count = 0;
        switch (last.Code)
        {
        case bil::Opcode::Jump:
        case bil::Opcode::Exit:
        case bil::Opcode::Call:
            targets[count++] = static_cast<Address>(last.Immediate);
            break;
        case bil::Opcode::Branch:
            targets[count++] = static_cast<Address>(last.Immediate);
            targets[count++] = last.Auxiliary;
            break;
        default:
            return;
        }
        std::vector<std::pair<Address, Address>> decided;
        for (std::size_t i = 0; i < count; i++)
        {
            const std::optional<Address> written = flagsWrittenFrom(targets[i]);
            if (!written)
            {
                return;
            }
            decided.emplace_back(targets[i], *written);
        }
        operations.pop_back();
        const auto unspecified = static_cast<std::uint32_t>(operations.size());
        operations.push_back({ .Code = bil::Opcode::Unspecified, .DataType = bil::Type::Flags, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = last.Source });
        operations.push_back({ .Code = bil::Opcode::SetState, .DataType = bil::Type::Flags, .Operands = { unspecified }, .Immediate = lift::slots::Status, .Auxiliary = 0, .Source = last.Source });
        operations.push_back(last);
        lifted.Decided = std::move(decided);
    }

    void Translator::unspecifyEntryFlags(bil::Block& block)
    {
        // Two operations before the others, which read each other by their indices.
        std::vector<bil::Operation>& operations = block.Operations;
        constexpr std::uint32_t Added = 2;
        for (bil::Operation& operation : operations)
        {
            const std::uint32_t count = bil::operandCount(operation);
            for (std::uint32_t i = 0; i < count; i++)
            {
                operation.Operands[i] += Added;
            }
        }
        const Address source = operations.empty() ? block.Start : operations.front().Source;
        operations.insert(operations.begin(), { { .Code = bil::Opcode::Unspecified, .DataType = bil::Type::Flags, .Operands = {}, .Immediate = 0, .Auxiliary = 0, .Source = source }, { .Code = bil::Opcode::SetState, .DataType = bil::Type::Flags, .Operands = { 0 }, .Immediate = lift::slots::Status, .Auxiliary = 0, .Source = source } });
    }

    Result<Translator::LiftedBlock> Translator::liftDecoded(Address entry, std::span<DecodedInstruction> decoded, magnum::StackOperations stack, std::optional<X87State> shape) const
    {
        Throughput::Stages stages(TranslationStage::Lift);
        LiftedBlock lifted{ .Code = { .Layout = &lift::guestLayout(), .Start = entry, .Operations = {} }, .Prepared = {}, .Unoptimized = {}, .InstructionCount = 0, .LiftedOperationCount = 0, .Decided = {}, .Assumed = {}, .EntryFlagsUnspecified = false };
        bil::Block& block = lifted.Code;
        lift::Lifter lifter(block);
        if (decoded.empty())
        {
            lifter.undecodable(entry);
        }
        else
        {
            // The rules' bIL in place of the instructions they take, where they have it.
            const RuleTable::Reading reading(m_Rules);
            std::vector<Ruling> rulings;
            std::vector<RuleContext> contexts;
            std::vector<lift::RuleRun> runs;
            if (!reading.rules().empty())
            {
                rulings = rule(decoded, reading.rules());
                contexts.reserve(rulings.size());
                for (const Ruling& ruling : rulings)
                {
                    const RuleContext& context = contexts.emplace_back(decoded, ruling.Index, m_Based, *this);
                    runs.push_back({ .Index = ruling.Index, .Count = ruling.Count, .Rule = ruling.Rule, .Context = &context });
                }
            }
            lifted.InstructionCount = lifter.lift(decoded, runs);
        }
        if ((m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::ExitFlags)) != 0)
        {
            unspecifyExitFlags(lifted);
        }
        lifted.LiftedOperationCount = block.Operations.size();
        if (dumping())
        {
            lifted.Unoptimized = block;
        }
        stages.next(TranslationStage::Optimize);
        // The slots of what lifted.Assumed has, in its order.
        std::vector<std::uint32_t> assumedSlots;
        if (shape)
        {
            // The stack's operations as the reads of its top and tags they are made of,
            // which then read the shape assumed.
            if (stack == magnum::StackOperations::Expanded)
            {
                magnum::expandStackOperations(block);
            }
            const bil::StateLayout& layout = *block.Layout;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> known{ { lift::slots::FPUTop, shape->Top }, { lift::slots::FPUTags, std::uint32_t{ shape->Tags } } };
            if (shape->Control)
            {
                known.emplace_back(lift::slots::FPUControl, *shape->Control);
            }
            for (const auto [slot, value] : known)
            {
                if (magnum::assumeEntryState(block, slot, value))
                {
                    const bil::Slot& assumed = layout.slot(slot);
                    lifted.Assumed.push_back({ .Offset = assumed.Home.Offset, .Size = static_cast<std::uint8_t>(bil::bitWidth(assumed.DataType) / 8), .Value = value });
                    assumedSlots.push_back(slot);
                }
            }
        }
        if (!assumedSlots.empty() && (m_Optimizations & static_cast<LoweringOptimizations>(LoweringOptimization::Found)) != 0 && flagsWrittenFrom(entry))
        {
            unspecifyEntryFlags(block);
            lifted.EntryFlagsUnspecified = true;
        }
        magnum::optimize(block, stack);
        if (!assumedSlots.empty())
        {
            // What the block leaves of what it assumed where it was entered is the
            // context's already.
            for (std::size_t i = 0; i < assumedSlots.size(); i++)
            {
                magnum::eliminateUnchangedState(block, assumedSlots[i], lifted.Assumed[i].Value);
            }
            magnum::eliminateDeadOperations(block);
        }
        stages.next(TranslationStage::Prepare);
        auto prepared = bil::Interpreter::prepare(block);
        stages.stop();
        if (!prepared)
        {
            return fail(ErrorCode::Unsupported, std::format("cannot interpret the block at {:#x}: {}\n{}", entry, prepared.error().Message, bil::print(block)));
        }
        lifted.Prepared = std::move(*prepared);
        m_Log.print(LogCategory::Translation, "lifted 0x{:08X}: {} instructions, {} operations", entry, lifted.InstructionCount, lifted.LiftedOperationCount);
        m_Log.print(LogCategory::Optimization, "0x{:08X}: {} operations, {} after", entry, lifted.LiftedOperationCount, block.Operations.size());
        return lifted;
    }

    bool Translator::unassume(Address entry) const
    {
        const std::scoped_lock locked(m_UnassumedLock);
        return m_Unassumed.insert(entry).second;
    }

    std::optional<X87Effect> Translator::x87EffectOf(Address entry, std::vector<std::pair<Address, Address>>& read) const
    {
        bool bounded = false;
        return followX87Effect(entry, 0, bounded, read);
    }

    std::optional<std::uint64_t> Translator::hashOf(std::span<const std::pair<Address, Address>> ranges) const noexcept
    {
        std::uint64_t hash = 0xCBF29CE484222325;
        for (const auto& [first, end] : ranges)
        {
            if (m_Mapping.readableBytes(first) < end - first)
            {
                return std::nullopt;
            }
            for (Address at = first; at < end; at++)
            {
                hash = (hash ^ load<std::uint8_t>(at)) * 0x100000001B3;
            }
        }
        return hash;
    }

    std::optional<X87Effect> Translator::followX87Effect(Address entry, std::uint32_t depth, bool& bounded, std::vector<std::pair<Address, Address>>& read) const
    {
        // Bound functions are the host's, which leave the x87 alone.
        if (m_Bindings.contains(entry))
        {
            return X87Effect{};
        }
        {
            const std::scoped_lock locked(m_X87EffectLock);
            if (const auto found = m_X87Effect.find(entry); found != m_X87Effect.end() && hashOf(found->second.Read) == std::optional(found->second.Hash))
            {
                read.insert(read.end(), found->second.Read.begin(), found->second.Read.end());
                return found->second.Effect;
            }
        }
        // Calls followed deep, and blocks followed in one function, at most.
        constexpr std::uint32_t MaxDepth = 4;
        constexpr std::uint32_t MaxBlocks = 256;
        std::vector<std::pair<Address, Address>> ranges;
        bool controlKept = true;
        const auto found = [&]() -> std::optional<X87Effect>
        {
            if (depth == MaxDepth)
            {
                bounded = true;
                return std::nullopt;
            }
            struct Pending
            {
                Address At;
                std::int32_t Count;
            };
            std::vector<Pending> pending{ { .At = entry, .Count = 0 } };
            std::unordered_map<Address, std::int32_t> seen;
            std::optional<std::int32_t> returned;
            std::vector<DecodedInstruction> decoded;
            bil::Block block{ .Layout = &lift::guestLayout(), .Start = 0, .Operations = {} };
            while (!pending.empty())
            {
                const Pending next = pending.back();
                pending.pop_back();
                if (const auto [at, inserted] = seen.emplace(next.At, next.Count); !inserted)
                {
                    // Reached with another count: what follows has none.
                    if (at->second != next.Count)
                    {
                        return std::nullopt;
                    }
                    continue;
                }
                if (seen.size() > MaxBlocks || m_Bindings.contains(next.At) || m_Mapping.readableBytes(next.At) == 0)
                {
                    return std::nullopt;
                }
                static_cast<void>(decode(next.At, decoded));
                if (decoded.empty())
                {
                    return std::nullopt;
                }
                block.Start = next.At;
                block.Operations.clear();
                lift::Lifter lifter(block);
                const std::uint32_t lifted = lifter.lift(decoded);
                if (lifted == 0)
                {
                    return std::nullopt;
                }
                ranges.emplace_back(next.At, decoded[lifted - 1].next());
                std::int32_t count = next.Count;
                for (const bil::Operation& operation : block.Operations)
                {
                    switch (operation.Code)
                    {
                    case bil::Opcode::PushState:
                        count++;
                        break;
                    case bil::Opcode::PopState:
                        count -= static_cast<std::int32_t>(operation.Auxiliary);
                        break;
                    case bil::Opcode::HoldState:
                        return std::nullopt;
                    case bil::Opcode::SetState:
                        // The top or the tags changed other than by a push or a pop.
                        if (operation.Immediate == lift::slots::FPUTop || operation.Immediate == lift::slots::FPUTags)
                        {
                            return std::nullopt;
                        }
                        controlKept = controlKept && operation.Immediate != lift::slots::FPUControl;
                        break;
                    case bil::Opcode::ExitIf:
                    case bil::Opcode::Jump:
                    case bil::Opcode::Exit:
                        pending.push_back({ .At = static_cast<Address>(operation.Immediate), .Count = count });
                        break;
                    case bil::Opcode::Branch:
                        pending.push_back({ .At = static_cast<Address>(operation.Immediate), .Count = count });
                        pending.push_back({ .At = operation.Auxiliary, .Count = count });
                        break;
                    case bil::Opcode::Call: {
                        const auto called = static_cast<Address>(operation.Immediate);
                        const std::optional<X87Effect> effect = called == operation.Auxiliary ? std::optional(X87Effect{}) : followX87Effect(called, depth + 1, bounded, ranges);
                        if (!effect)
                        {
                            return std::nullopt;
                        }
                        controlKept = controlKept && effect->ControlKept;
                        pending.push_back({ .At = operation.Auxiliary, .Count = count + effect->Count });
                        break;
                    }
                    case bil::Opcode::Return:
                        if (returned && *returned != count)
                        {
                            return std::nullopt;
                        }
                        returned = count;
                        break;
                    case bil::Opcode::Indirect:
                    case bil::Opcode::CallIndirect:
                        return std::nullopt;
                    default:
                        // A stop ends the way: it returns no count.
                        break;
                    }
                }
            }
            if (!returned)
            {
                return std::nullopt;
            }
            return X87Effect{ .Count = *returned, .ControlKept = controlKept };
        }();
        read.insert(read.end(), ranges.begin(), ranges.end());
        // What the bound on calls cut short may be known from a call less deep.
        if (!bounded)
        {
            const std::scoped_lock locked(m_X87EffectLock);
            if (const std::optional<std::uint64_t> hash = hashOf(ranges))
            {
                m_X87Effect.insert_or_assign(entry, FoundEffect{ .Effect = found, .Read = ranges, .Hash = *hash });
            }
        }
        return found;
    }

    Result<std::optional<TranslatedBlock>> Translator::lift(Address entry, bool bypass, bil::Block* kept) const
    {
        if (m_Mapping.readableBytes(entry) == 0)
        {
            return std::nullopt;
        }
        const Throughput::Clock::time_point started = Throughput::Clock::now();
        thread_local std::vector<DecodedInstruction> s_Lifted;
        std::vector<DecodedInstruction>& decoded = s_Lifted;
        auto made = liftBlock(entry, decoded, true);
        if (!made)
        {
            return std::unexpected(std::move(made.error()));
        }
        if (kept != nullptr)
        {
            *kept = made->Code;
        }
        const std::uint32_t count = made->InstructionCount;
        TranslatedBlock lifted{ .Entry = entry, .HostStart = 0, .HostSize = 0, .IndirectStart = 0, .Instructions = {}, .Spans = {}, .ReturnChecks = {}, .PatchPoints = {}, .CounterSlot = {}, .Bypass = bypass, .Interpreted = {}, .Operations = {}, .Lowered = false, .Accesses = {}, .Probes = {}, .Decided = {}, .Vendor = false, .Assumed = {} };
        lifted.Instructions.reserve(std::max<std::uint32_t>(count, 1));
        for (std::uint32_t i = 0; i < count; i++)
        {
            lifted.Instructions.emplace_back(0, decoded[i].Address);
        }
        if (count == 0)
        {
            lifted.Instructions.emplace_back(0, entry);
        }
        lifted.Interpreted = InterpretedBlock{ .Code = std::move(made->Prepared), .FirstNext = count != 0 ? decoded[0].next() : entry };
        lifted.Decided = std::move(made->Decided);
        if (dumping())
        {
            std::vector<DumpedSegment> segments;
            segments.push_back({ .Lifted = std::move(*made->Unoptimized), .Optimized = std::move(made->Code) });
            dump(lifted, std::span(decoded).first(count), std::move(segments), {}, 0, 0, false);
        }
        Throughput::finish(started, guestBytes(std::span(decoded).first(count)), m_Log);
        return lifted;
    }

    std::size_t Translator::guestBytes(std::span<const DecodedInstruction> instructions) noexcept
    {
        std::size_t bytes = 0;
        for (const DecodedInstruction& instruction : instructions)
        {
            bytes += instruction.Instruction.length;
        }
        return bytes;
    }

    void Translator::discard(std::uintptr_t hostStart) const noexcept
    {
        m_Runtime.release(reinterpret_cast<void*>(hostStart - IndirectEntrySize));
    }

    std::string Translator::describe(Address address) const
    {
        const std::size_t readable = m_Mapping.readableBytes(address);
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (readable == 0 || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&m_Decoder, toPointer<const void>(address), std::min<std::size_t>(readable, ZYDIS_MAX_INSTRUCTION_LENGTH), &instruction, operands)))
        {
            return {};
        }
        char text[256];
        if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&m_Formatter, &instruction, operands, instruction.operand_count_visible, text, sizeof(text), address, nullptr)))
        {
            return {};
        }
        return text;
    }

    std::vector<Translator::Ruling> Translator::rule(std::span<DecodedInstruction> block, const std::vector<RuleTable::Entry>& rules) const
    {
        std::vector<Ruling> rulings;
        for (std::uint32_t index = 0; index < block.size(); index++)
        {
            const RuleContext context(block, index, m_Based, *this);
            for (const RuleTable::Entry& entry : rules)
            {
                const std::uint32_t count = ruledCount(block, index, entry.Rule->match(context));
                if (count == 0)
                {
                    continue;
                }
                rulings.push_back({ index, count, entry.Rule.get() });
                for (std::uint32_t i = index; i < index + count; i++)
                {
                    block[i].Ruled = true;
                }
                m_Log.print(LogCategory::Translation, "rule {} at 0x{:08X}, {} instructions", entry.Rule->name(), block[index].Address, count);
                index += count - 1;
                break;
            }
        }
        return rulings;
    }
}
