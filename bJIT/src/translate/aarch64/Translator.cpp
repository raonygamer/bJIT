#include "translate/Translator.hpp"

#include "execute/BindingTable.hpp"
#include "guest/Arena.hpp"
#include "magnum/StackForwarding.hpp"
#include "translate/EncodingErrors.hpp"
#include "translate/WatchTable.hpp"
#include "translate/WritePlan.hpp"
#include "translate/aarch64/Branches.hpp"
#include "translate/aarch64/Registers.hpp"
#include "xbe/Image.hpp"

#include <bjit/guest/Machine.hpp>

#include <asmjit/arm/arm_utils.h>

#include <algorithm>
#include <bit>
#include <bitset>
#include <format>
#include <limits>
#include <memory_resource>
#include <numbers>

namespace bjit::translate
{
    namespace
    {
        using namespace asmjit;
        using namespace aarch64;
        using execute::ThreadContext;
        using guest::TranslationStage;
        using magnum::StackForwarding;

        /// @param reg An i386 register or one of its subregisters.
        /// @return W0-W7 in encoding order. AH through BH share the low four words.
        Gp Register(ZydisRegister reg)
        {
            if (reg == ZYDIS_REGISTER_NONE)
            {
                return wzr;
            }
            if (reg >= ZYDIS_REGISTER_AL && reg <= ZYDIS_REGISTER_BH)
            {
                return w((reg - ZYDIS_REGISTER_AL) % 4);
            }
            if (reg >= ZYDIS_REGISTER_AX && reg <= ZYDIS_REGISTER_DI)
            {
                return w(reg - ZYDIS_REGISTER_AX);
            }
            return w(reg - ZYDIS_REGISTER_EAX);
        }

        /// @param reg An i386 integer register.
        /// @return Its low bit in its containing word.
        unsigned ShiftOf(ZydisRegister reg)
        {
            return reg >= ZYDIS_REGISTER_AH && reg <= ZYDIS_REGISTER_BH ? 8 : 0;
        }

        /// @param address Address to dispatch to.
        /// @param a Destination assembler.
        void StoreIP(Assembler& a, guest::Address address)
        {
            a.mov(w16, address);
            a.str(w16, Field(offsetof(ThreadContext, EIP)));
        }

        /// Emits an absolute transfer independent of the distance between JIT allocations.
        /// @param a Destination assembler.
        /// @param stub Permanent stub address.
        void Transfer(Assembler& a, void* stub)
        {
            a.mov(x16, reinterpret_cast<std::uintptr_t>(stub));
            a.br(x16);
        }

        /// Only indirect transfers enter the check. A hit falls through to the block.
        /// @param a Destination assembler.
        /// @param entry Guest key whose low 16 bits selected this table slot.
        /// @return Offset of the indirect check within the common prefix.
        std::size_t EmitIndirectEntry(Assembler& a, guest::Address entry)
        {
            static_assert(BlockLinker::IndirectIndexBits == 16);
            constexpr auto check = IndirectEntrySize - 3 * sizeof(std::uint32_t);
            const Label miss = a.new_label();
            a.bind(miss);
            a.ldr(x16, Field(offsetof(ThreadContext, IndirectMiss)));
            a.br(x16);
            while (a.offset() < check)
                a.nop();
            a.movz(w16, entry >> 16);
            a.cmp(w16, Target, lsr(16));
            a.b_ne(miss);
            return check;
        }

        /// Emits a hook or conditional debugger stop without touching guest registers.
        /// @param a Destination assembler.
        /// @param stub Hook entry.
        /// @param instruction Guest location and control flow.
        /// @param debug Whether the instruction debugger is active.
        void EmitHook(Assembler& a, void* stub, const DecodedInstruction& instruction, bool debug)
        {
            const Label resume = a.new_label();
            if (debug)
            {
                if (!instruction.Hooked)
                {
                    a.ldr(x16, Field(offsetof(ThreadContext, DebugProbes)));
                    a.ldrb(w16, ptr(x16, execute::ProbeIndex(instruction.Address)));
                    a.cbz(w16, resume);
                }
                auto flow = execute::DebugFlow::Other;
                if (instruction.Instruction.meta.category == ZYDIS_CATEGORY_CALL)
                {
                    flow = execute::DebugFlow::Call;
                }
                else if (instruction.Instruction.meta.category == ZYDIS_CATEGORY_RET)
                {
                    flow = execute::DebugFlow::Return;
                }
                a.mov(w16, std::uint32_t(flow));
                a.strb(w16, Field(offsetof(ThreadContext, Flow)));
            }
            StoreIP(a, instruction.Address);
            a.mov(w16, instruction.GetNextAddress());
            a.str(w16, Field(offsetof(ThreadContext, HookNext)));
            a.adr(x16, resume);
            a.str(x16, Field(offsetof(ThreadContext, HookResume)));
            Transfer(a, stub);
            a.bind(resume);
        }

        /// Encodes FCMP's less, equal and unordered cases as CF, ZF and PF.
        /// @param a Destination assembler.
        /// @param status True for C0/C3/C2 instead of EFLAGS.
        /// @param testStatus Use the flag registers for C0 and C2 when TEST AH follows FNSTSW.
        void CompareFlags(Assembler& a, bool status, bool testStatus = false)
        {
            // FCMP sets N for less and V for unordered, never both. The
            // signed LT condition therefore gives the guest carry directly.
            const auto c0 = testStatus ? Auxiliary : w9;
            a.cset(c0, CondCode::kLT);
            if (status)
            {
                const auto c2 = testStatus ? CV : w8;
                a.cset(c2, CondCode::kVS);
                // C3 is set for equal or unordered. CSET leaves bit one
                // clear, so inserting C0 also clears C1.
                a.csinc(w10, c2, wzr, CondCode::kNE);
                a.bfi(Status, c0, 8, 2);
                a.bfi(Status, c2, 10, 1);
                a.bfi(Status, w10, 14, 1);
            }
            else
            {
                // Only ordered, unequal comparisons have a nonzero low word.
                // Equality still needs odd parity. Unordered leaves both halves zero.
                // The equality correction in bit 32 also clears AF in bit 4.
                a.mov(Auxiliary.x(), std::uint64_t(1) << 32);
                a.cset(w8, CondCode::kVC);
                a.csel(FlagResult.x(), Auxiliary.x(), x8, CondCode::kEQ);
                a.lsl(CV, w9, CarryBit);
            }
        }

        /// @param op Conditional jump following a floating comparison.
        /// @return Matching FCMP condition, including unordered operands.
        std::optional<CondCode> FloatCondition(ZydisMnemonic op)
        {
            switch (op)
            {
            case ZYDIS_MNEMONIC_JB:
                return CondCode::kLT;
            case ZYDIS_MNEMONIC_JNB:
                return CondCode::kGE;
            case ZYDIS_MNEMONIC_JBE:
                return CondCode::kLE;
            case ZYDIS_MNEMONIC_JNBE:
                return CondCode::kGT;
            case ZYDIS_MNEMONIC_JP:
                return CondCode::kVS;
            case ZYDIS_MNEMONIC_JNP:
                return CondCode::kVC;
            default:
                return std::nullopt;
            }
        }

        /// A comparison and its branch back to the same block.
        struct LoopBranch
        {
            std::uint8_t Source; ///< Instruction whose inputs survive until the branch.
            CondCode Condition;  ///< Native condition for re-entry.
        };

        /// Action for a MOV in a zero-terminated byte loop.
        enum class ByteAction : std::uint8_t
        {
            None,
            Scan,
            CopyLoad,
            CopyStore
        };

        /// Which part of a signed TEST the taken edge observes.
        enum class SignedTest : std::uint8_t
        {
            None,
            Compare,
            Negative,
            Nonnegative
        };

        /// How a guest instruction makes its flags available.
        struct FlagPlan
        {
            std::optional<CondCode> Select;         ///< Subtraction feeding a conditional operation.
            std::optional<LoopBranch> Loop;         ///< Condition on the block's own back edge.
            std::optional<std::uint8_t> CopySource; ///< Register feeding a folded MOV and operation.
            bool Guarded : 1;                       ///< A short forward branch controls this assignment.
            bool SignCorrection : 1;                ///< A nonnegative input skips a floating addition.
            bool MultiplyAdd : 1;                   ///< IMUL and ADD share a single MADD.
            bool TestStatus : 1;                    ///< Forward C0, C2 and C3 to TEST AH.
            bool FloatAH : 1;                       ///< Direct LAHF from FCMP.
            SignedTest Sign : 2;                    ///< Signed condition on a full-width TEST result.
            bool BitBranch : 1;                     ///< A single tested bit feeds TBZ or TBNZ.
            ByteAction Scan : 2;                    ///< MOV in a vectorized byte loop.
            bool SaveResult : 1;                    ///< Keep a comparison across intervening instructions.
            bool AnotherCall : 1;                   ///< The fallthrough reaches another call with the same stacked link.
            unsigned Live;                          ///< Output flags needed in guest registers.
            std::optional<CondCode> Native;         ///< NZCV is still valid after packing live guest flags.
            std::optional<CondCode> Branch;         ///< A jump using the preceding comparison directly.
        };

        /// A direct A64 lowering. W0-W7 and Q0-Q7 stay resident across blocks.
        /// W8-W17 and V28-V31 are scratch. X18 is never allocated.
        class BlockBuilder final : public RuleEmitter
        {
        public:
            /// @param output Destination assembler.
            /// @param owner Translator used to query flags for a rule.
            /// @param file XBE reservation independent of tracked guest allocations.
            /// @param result Block metadata and counters.
            /// @param instructions Guest instructions after T1.
            /// @param exitAddress Dispatcher exit.
            /// @param hasBase Whether memory needs the arena base.
            /// @param profiling Record host spans for the code map.
            BlockBuilder(Assembler& output, const Translator& owner, const xbe::File& file, Assembled& result, std::span<const DecodedInstruction> instructions, void* exitAddress, bool hasBase, bool profiling) :
                a(output),
                translator(owner),
                image(file),
                assembled(result),
                block(result.Translation),
                decoded(instructions),
                exitStub(exitAddress),
                based(hasBase),
                directFields(!hasBase && block.T2 && !block.Debug && guest::Arena::HasIdentityGuard()),
                record(profiling)
            {
                startLabel = a.new_label();
                a.bind(startLabel);
            }

            Assembler& GetAssembler() noexcept override
            {
                return a;
            }

            std::span<const DecodedInstruction> GetBlock() const noexcept override
            {
                return decoded;
            }

            std::uint32_t GetIndex() const noexcept override
            {
                return index;
            }

            bool IsBased() const noexcept override
            {
                return based;
            }

            bool AreFlagsLiveAfter(std::uint32_t count) const override
            {
                return translator.AreFlagsLiveAtEntry(decoded.subspan(std::min<std::size_t>(index + count, decoded.size())));
            }

            /// @return The current floating return truncated to an integer in X8.
            Gp TruncateFloat() override;
            /// Emits one argument reduction for both results.
            /// @param radians Input, consumed by range reduction.
            /// @param sine FP64 sine output.
            /// @param cosine FP64 cosine output.
            void SineCosine(Vec radians, Vec sine, Vec cosine) override;

            Gp GetHostRegister(ZydisRegister reg) const override
            {
                return Register(reg);
            }

            std::optional<Mem> GetMemory(const ZydisDecodedOperand& operand) override
            {
                if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.type != ZYDIS_MEMOP_TYPE_MEM)
                {
                    return std::nullopt;
                }
                return Memory(operand);
            }

            bool MarkWritten(const ZydisDecodedOperand& memory) override
            {
                if (!GetMemory(memory))
                {
                    return false;
                }
                Mark(memory);
                return true;
            }

            Mem AddConstant(std::span<const std::byte> bytes, std::uint32_t alignment) override
            {
                const Label data = a.new_label();
                literals.push_back({ data, alignment, { bytes.begin(), bytes.end(), &temporary } });
                return ptr(data);
            }

            void JumpTo(guest::Address address) override
            {
                Flush();
                if (inRule)
                    LoadResult(a);
                Direct(address, false);
                ended = true;
            }

            /// @param address Guest destination whose link slot is needed in X15.
            void LinkAddress(guest::Address address)
            {
                // The miss stub and linker only need the guest destination.
                // BLR keeps each call's continuation separate in X30.
                a.adr(x15, Destination(links, address));
            }

            /// @param ins Guest operation between accesses to a cached host address.
            /// @return Whether its fallthrough leaves X15 and X16 intact.
            static bool PreservesLinks(const DecodedInstruction& ins)
            {
                if (ins.IsBarrier() || ins.Ruled)
                    return false;
                // A taken branch can overwrite both registers on its way out.
                if (ins.Instruction.meta.category == ZYDIS_CATEGORY_COND_BR)
                    return true;
                switch (ins.Instruction.mnemonic)
                {
                case ZYDIS_MNEMONIC_MOVAPS:
                case ZYDIS_MNEMONIC_MOVUPS:
                case ZYDIS_MNEMONIC_MOVSS:
                case ZYDIS_MNEMONIC_ADDSS:
                case ZYDIS_MNEMONIC_SUBSS:
                case ZYDIS_MNEMONIC_MULSS:
                case ZYDIS_MNEMONIC_COMISS:
                case ZYDIS_MNEMONIC_UCOMISS:
                case ZYDIS_MNEMONIC_XORPS:
                case ZYDIS_MNEMONIC_MOV:
                case ZYDIS_MNEMONIC_MOVSX:
                case ZYDIS_MNEMONIC_MOVZX:
                case ZYDIS_MNEMONIC_LEA:
                case ZYDIS_MNEMONIC_AND:
                case ZYDIS_MNEMONIC_OR:
                case ZYDIS_MNEMONIC_XOR:
                case ZYDIS_MNEMONIC_IMUL:
                case ZYDIS_MNEMONIC_NOT:
                case ZYDIS_MNEMONIC_ROL:
                case ZYDIS_MNEMONIC_ROR:
                case ZYDIS_MNEMONIC_SHL:
                case ZYDIS_MNEMONIC_SHR:
                case ZYDIS_MNEMONIC_SAR:
                case ZYDIS_MNEMONIC_ADD:
                case ZYDIS_MNEMONIC_SUB:
                case ZYDIS_MNEMONIC_INC:
                case ZYDIS_MNEMONIC_DEC:
                case ZYDIS_MNEMONIC_TEST:
                case ZYDIS_MNEMONIC_CMP:
                    return true;
                default:
                    return ins.Instruction.meta.category == ZYDIS_CATEGORY_CMOV;
                }
            }

            /// Keep the link slot in X15 and the entry in X16 across simple
            /// loops. X17 can hold one global page or indexed table base.
            void PrepareLoop()
            {
                std::optional<std::uint32_t> global;
                for (const auto& ins : decoded.first(decoded.size() - 1))
                {
                    if (!PreservesLinks(ins))
                        return;
                    for (unsigned n = 0; n < ins.Instruction.operand_count_visible; ++n)
                    {
                        const auto& operand = ins.Operands[n];
                        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY || operand.mem.base != ZYDIS_REGISTER_NONE)
                            continue;
                        constexpr unsigned mask = (1u << guest::WriteMarks::PageShift) - 1;
                        const auto offset = std::uint32_t(operand.mem.disp.value);
                        const auto address = operand.mem.index == ZYDIS_REGISTER_NONE ? offset & ~mask : offset;
                        if (global && *global != address)
                            return;
                        global = address;
                    }
                }
                LinkAddress(decoded.front().Address);
                a.adr(x16, startLabel);
                if (global)
                    GlobalBase(*global);
                loopBody = a.new_label();
                a.bind(loopBody);
            }

            /// @param address Guest destination of the linked edge.
            /// @param call Whether to leave a return address in X30.
            void Direct(guest::Address address, bool call)
            {
                // Branches with complete flags can enter here after another
                // edge has prepared its flags and restored the caller link.
                if (!call && !readyExits.empty())
                {
                    const auto exit = std::ranges::find(readyExits, address, &Link::Address);
                    if (exit != readyExits.end() && !a.code()->is_label_bound(exit->Slot))
                        a.bind(exit->Slot);
                }
                LinkAddress(address);
                a.ldar(x16, ptr(x15));
                if (call)
                    a.blr(x16);
                else
                    a.br(x16);
            }

            void ReturnFromFunction(std::uint16_t release) override
            {
                Flush();
                if (inRule)
                    LoadResult(a);
                if (!returnReady)
                {
                    if (!based && 4 + release <= 255)
                        a.ldr(Target, ptr_post(ESP.x(), 4 + release));
                    else
                    {
                        a.ldr(Target, ptr(Base, x4));
                        Offset(ESP, ESP, 4 + release);
                    }
                }
                a.ret(x30);
                ended = true;
            }

            /// @return Current offset from the direct entry.
            std::uint32_t Position() const
            {
                return static_cast<std::uint32_t>(a.offset() - IndirectEntrySize);
            }

            /// Appends independently patchable data after the instruction stream.
            /// @param directMiss Initial destination of each direct edge.
            void Finish(void* directMiss)
            {
                // Only the taken path needs guest flags. Comparisons with the
                // same target share the conversion and the patchable link.
                for (const auto& exit : equalExits)
                {
                    a.bind(exit.Slot);
                    // CMP of equals and TEST yielding zero agree on all six flags.
                    a.mov(FlagResult.x(), std::uint64_t{ 1 } << ClearAF);
                    a.mov(CV, wzr);
                    Direct(exit.Address, false);
                }
                for (const auto& exit : decrementExits)
                {
                    a.bind(exit.Slot);
                    // DEC produced zero from one. Neither AF nor OF is set.
                    a.mov(FlagResult.x(), std::uint64_t{ 1 } << ClearAF);
                    a.bfc(CV, OverflowBit, 1);
                    Direct(exit.Address, false);
                }
                for (const auto& exit : testExits)
                {
                    a.bind(exit.Slot);
                    a.mov(CV, wzr);
                    if (!exit.Constant && exit.Width == 32 && exit.Value.id() != FlagResult.id())
                        StoreWordWithoutAF(exit.Value);
                    else
                    {
                        if (exit.Constant)
                            a.mov(FlagResult, exit.Constant);
                        else
                            StoreResult(exit.Value, exit.Width, true);
                        a.mov(Auxiliary, FlagResult);
                    }
                    Direct(exit.Address, false);
                }
                for (const auto& exit : compareExits)
                {
                    a.bind(exit.Slot);
                    if (exit.Source)
                    {
                        const auto& operands = decoded[*exit.Source].Operands;
                        WordArithmetic(ZYDIS_MNEMONIC_CMP, operands[0], operands[1], ComparisonState::Flags);
                    }
                    else
                        SaveCV(ArithmeticFlags, true);
                    Direct(exit.Address, false);
                }
                for (const auto& exit : floatExits)
                {
                    a.bind(exit.Slot);
                    CompareFlags(a, false);
                    Direct(exit.Address, false);
                }
                for (const auto& exit : readyExits)
                {
                    if (!a.code()->is_label_bound(exit.Slot))
                        Direct(exit.Address, false);
                }
                for (const auto& fault : divideFaults)
                {
                    a.bind(fault.Slot);
                    a.mov(w16, unsigned(guest::FaultKind::Arithmetic));
                    a.str(w16, Field(offsetof(ThreadContext, Fault)));
                    Stop(guest::StopReason::Fault, fault.Address);
                }
                if (!checks.empty())
                {
                    const auto start = Position();
                    if (savedMiss.is_valid())
                    {
                        a.bind(savedMiss);
                        a.ldr(x30, ptr_post(sp, 16));
                    }
                    a.bind(returnMiss);
                    // Only a retired check can publish an invalidation. Pair
                    // its release store with an acquire before reading the table.
                    a.dmb(Predicate::DB::kISHLD);
                    LookUp(a);
                    Span(start, CodePart::IndirectLookup);
                }
                block.InstructionBytes = Position();
                block.ReturnChecks.reserve(checks.size());
                for (const auto& check : checks)
                {
                    a.bind(check.Slot);
                    block.ReturnChecks.push_back({ Position(), guest::ThreadExitAddress + 1 });
                    a.embed_uint32(check.Expected);
                    a.bind(check.Original);
                    a.embed_uint32(check.Expected);
                }
                // All exits are known now, including the deferred conditional paths.
                block.Successors.reserve(links.size());
                for (const auto& link : links)
                {
                    a.align(AlignMode::kData, alignof(std::uintptr_t));
                    a.bind(link.Slot);
                    block.Successors.push_back(link.Address);
                    a.embed_uint64(reinterpret_cast<std::uintptr_t>(directMiss));
                    a.embed_uint32(link.Address);
                }
                for (const auto& literal : literals)
                {
                    a.align(AlignMode::kData, literal.Alignment);
                    a.bind(literal.At);
                    a.embed(literal.Bytes.data(), literal.Bytes.size());
                }
            }

            /// @param reason Why execution cannot continue.
            /// @param address Guest instruction to report.
            void Stop(guest::StopReason reason, guest::Address address)
            {
                Flush();
                StoreIP(a, address);
                a.mov(w16, std::uint32_t(reason));
                a.str(w16, Field(offsetof(ThreadContext, Stop)));
                Transfer(a, exitStub);
                ended = true;
            }

            /// Begins one guest instruction at an observer or optimization boundary.
            /// @param at Instruction index.
            /// @param plan Store marking plan.
            /// @param actions T2 stack rewrites for this block.
            /// @param live Flags needed after the instruction.
            void Begin(unsigned at, WritePlan plan, std::span<const StackForwarding::Action> actions, FlagPlan live)
            {
                index = at;
                // A conditional exit leaves X17 alone on the fallthrough.
                // Calls return a guest PC there. Observers may clobber it.
                if (at)
                {
                    const auto& previous = decoded[at - 1];
                    if (fieldBase != ZYDIS_REGISTER_NONE && !KeepsFieldBase(previous))
                        fieldBase = ZYDIS_REGISTER_NONE;
                    if (previous.IsBarrier() || previous.Ruled || previous.Instruction.meta.category == ZYDIS_CATEGORY_CALL)
                        globalAddress.reset();
                }
                marks = plan;
                rewrite = actions.empty() ? StackForwarding::Action{} : actions[at];
                nextRewrite = at + 1 < actions.size() && actions[at + 1].Kind != StackForwarding::Rewrite::None;
                flagsLive = live.Live;
                directBranch = live.Branch;
                nativeBranch = live.Native;
                copySource = live.CopySource;
                floatAH = live.FloatAH;
                testStatus = live.TestStatus;
                guarded = live.Guarded;
                signCorrection = live.SignCorrection;
                multiplyAdd = live.MultiplyAdd;
                signedTest = live.Sign;
                bitBranch = live.BitBranch;
                saveResult = live.SaveResult;
                anotherCall = live.AnotherCall;
                vectorScan = live.Scan;
                loopBranch = live.Loop;
                selection = live.Select;
                const auto& ins = decoded[index];
                if (EndsBlock(ins.Instruction) || rewrite.Kind != StackForwarding::Rewrite::None)
                    scalarXmm.reset();
                if (ins.IsBarrier() || ins.Ruled || block.Debug)
                {
                    scalarXmm.reset();
                    // Only an inline rule can claim a CALL. It consumes the
                    // caller's FP allocation without crossing a block edge.
                    if (ins.Ruled && ins.Instruction.mnemonic == ZYDIS_MNEMONIC_CALL)
                        FlushStack();
                    else
                        Flush();
                    framePointer = false;
                }
                else if (framePointer)
                {
                    for (unsigned i = 0; i < ins.Instruction.operand_count; ++i)
                    {
                        const auto& operand = ins.Operands[i];
                        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER && (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && (operand.reg.value == ZYDIS_REGISTER_EBP || operand.reg.value == ZYDIS_REGISTER_BP))
                            framePointer = false;
                    }
                }
                if (!CanMergeStack(ins))
                    FlushStack();
                block.Instructions.emplace_back(Position(), ins.Address);
                if (ins.Rewritten)
                {
                    Annotate(TranslationStage::T1);
                }
            }

            /// @param source Return value in the caller's frame, unused for a bare RET.
            /// @param end Exclusive end of the callee.
            void InlineLeaf(const ZydisDecodedOperand& source, guest::Address end)
            {
                const auto& call = decoded[index];
                const auto next = call.GetNextAddress();
                // CALL leaves the return PC below ESP even after RET. A
                // getter can read that slot, so store it before the load.
                LoadWord(w8, next);
                a.str(w8, Stack(-4));
                if (source.type != ZYDIS_OPERAND_TYPE_UNUSED)
                {
                    const auto value = Read(source, w0);
                    if (value.id() != w0.id())
                        a.mov(w0, value);
                }
                block.Inlined.emplace_back(next + std::uint32_t(call.Operands[0].imm.value.s), end);
            }

            /// @param rule Rule selected for this range.
            /// @param count Number of original instructions claimed.
            /// @param name Stable name for inspection.
            /// @param inlineEnd Exclusive end of an inlined target, or zero.
            /// @return Whether the rule supplied code.
            bool ApplyRule(const Rule& rule, unsigned count, const std::string* name, guest::Address inlineEnd)
            {
                const auto start = Position();
                // RuleEmitter exposes packed EFLAGS in W21, including at an exit
                // emitted by the rule. Linked blocks keep arithmetic flags in dedicated registers.
                if (!inlineEnd)
                    PackResult(a);
                inRule = !inlineEnd;
                const bool applied = rule.Translate(*this, count);
                inRule = false;
                if (!applied)
                    return false;
                const auto& last = decoded[index + count - 1];
                if (inlineEnd)
                    block.Inlined.emplace_back(last.GetNextAddress() + std::uint32_t(last.Operands[0].imm.value.s), inlineEnd);
                else if (!ended)
                    LoadResult(a);
                Span(start, CodePart::Rule);
                block.Changes.emplace_back(TranslationStage::Rule, decoded[index].Address, last.Address, name);
                if (!ended && !inlineEnd && EndsBlock(last.Instruction))
                {
                    Stop(guest::StopReason::UnsupportedInstruction, last.Address);
                }
                return true;
            }

            /// @return Whether control already left this block.
            bool HasEnded() const
            {
                return ended;
            }

            /// Lowers the current guest instruction.
            void Translate();

        private:
            /// A direct destination shared by matching exits.
            struct Link
            {
                Label Slot;             ///< Exit code or atomic link pointer.
                guest::Address Address; ///< Direct successor.
            };

            /// @param exits Edges requiring the same preparation before transfer.
            /// @param address Guest successor.
            /// @return The unique label for this destination in this group.
            Label Destination(std::pmr::vector<Link>& exits, guest::Address address)
            {
                const auto exit = std::ranges::find(exits, address, &Link::Address);
                return exit == exits.end() ? exits.emplace_back(a.new_label(), address).Slot : exit->Slot;
            }

            /// The taken path after a CMP and conditional jump.
            struct CompareExit
            {
                Label Slot;                     ///< Branch target.
                guest::Address Address;         ///< Guest destination.
                std::optional<unsigned> Source; ///< CMP whose inputs survive, if AF was deferred.
            };

            /// @param address Guest destination of the comparison guard.
            /// @return A shared exit when the same live operands recover its flags.
            Label CompareDestination(guest::Address address)
            {
                const auto same = [&](const CompareExit& exit)
                {
                    if (exit.Address != address)
                        return false;
                    if (!exit.Source || !deferredCompare)
                        return exit.Source == deferredCompare;
                    // ComparisonState::Flags reads the loaded value from W8
                    // or W9. The memory addresses that supplied it can differ.
                    const auto& lhs = decoded[*exit.Source].Operands;
                    const auto& rhs = decoded[*deferredCompare].Operands;
                    for (unsigned i = 0; i < 2; ++i)
                    {
                        if (lhs[i].size != rhs[i].size || lhs[i].type != rhs[i].type)
                            return false;
                        if (lhs[i].type == ZYDIS_OPERAND_TYPE_REGISTER && lhs[i].reg.value != rhs[i].reg.value)
                            return false;
                        if (lhs[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && lhs[i].imm.value.u != rhs[i].imm.value.u)
                            return false;
                    }
                    return true;
                };
                const auto found = std::ranges::find_if(compareExits, same);
                return found == compareExits.end() ? compareExits.emplace_back(a.new_label(), address, deferredCompare).Slot : found->Slot;
            }

            /// Keep the TEST result for ordered exits and nonzero exits.
            struct TestExit
            {
                Label Slot;             ///< Branch target.
                guest::Address Address; ///< Guest destination.
                Gp Value;               ///< Original test value.
                unsigned Width;         ///< Tested width.
                std::uint32_t Constant; ///< Sign-extended bit mask for a TBNZ exit, otherwise zero.
            };

            /// A guest continuation which may be invalidated.
            struct Check
            {
                Label Slot;              ///< Expected guest address.
                Label Original;          ///< Immutable guest return address.
                guest::Address Expected; ///< Fallthrough.
            };

            /// A rule's constant pool entry.
            struct Literal
            {
                Label At;                          ///< Address in the data tail.
                unsigned Alignment;                ///< Required byte alignment.
                std::pmr::vector<std::byte> Bytes; ///< Owned constant data.
            };

            Assembler& a;                                ///< A64 instruction stream.
            const Translator& translator;                ///< Owner of the shared flag walk.
            const xbe::File& image;                      ///< Permanent extent of the guest executable.
            Assembled& assembled;                        ///< Current translation.
            Block& block;                                ///< Metadata for this block.
            std::span<const DecodedInstruction> decoded; ///< Original instruction locations.
            void* exitStub;                              ///< Unlinked dispatcher target.
            bool based;                                  ///< Addressing mode.
            bool directFields;                           ///< Short identity offsets above 4 GB hit a guard.
            bool record;                                 ///< Emit profiling metadata.
            bool inRule = false;                         ///< A rule owns the packed flags until its next exit.
            std::optional<std::uint32_t> globalAddress;  ///< Absolute address currently in X17.
            bool framePointer = false;                   ///< EBP still contains a known stack address.
            bool ended = false;                          ///< No fallthrough remains.
            unsigned index = 0;                          ///< Current guest instruction.
            unsigned flagsLive = ArithmeticFlags;        ///< Live output flags.
            WritePlan marks;                             ///< Coalesced stores.
            StackForwarding::Action rewrite;             ///< T2 plan.
            std::optional<CondCode> nativeBranch;        ///< Native condition with complete guest flags.
            std::optional<CondCode> directBranch;        ///< Branch before packing flags.
            Label startLabel;                            ///< Direct entry for a linked loop.
            Label loopBody;                              ///< Re-entry after loading invariant addresses.
            bool returnReady = false;                    ///< The final POP also loaded the return address.
            std::optional<std::uint8_t> complement;      ///< Source of a mask completed by the next NOT or AND.
            bool pendingMask = false;                    ///< A following AND consumes the subtraction condition.
            unsigned wholeSet = 0;                       ///< Index of a SETcc that also clears the upper bytes.
            bool extendedSet = false;                    ///< The preceding CSET also implemented this MOVZX.
            std::optional<CondCode> selection;           ///< Select directly from the subtraction flags.
            std::optional<LoopBranch> loopBranch;        ///< Native back edge.
            std::optional<std::uint8_t> copySource;      ///< Original source of a register copy.
            bool guarded = false;                        ///< Only update the destination on the fallthrough.
            bool signCorrection = false;                 ///< Branch and FADD share the current FP allocation.
            bool multiplyAdd = false;                    ///< Emit the combined result at the multiply.
            bool testStatus = false;                     ///< An x87 status test consumes the comparison bits directly.
            bool floatAH = false;                        ///< FCMP provides the value of AH.
            SignedTest signedTest = SignedTest::None;    ///< Signed TEST guard, distinct from a floating comparison.
            bool bitBranch = false;                      ///< Single-bit TEST or its consuming branch.
            unsigned shiftedAt = 0;                      ///< Index of an operation with a folded shift.
            Gp shiftedInput;                             ///< Value before the folded shift.
            arm::Shift shiftedBy = lsl(0);               ///< Shift on the native second operand.
            unsigned fieldTest = 0;                      ///< A narrow load supplied the signed TEST result in W28.
            unsigned testedBit = 0;                      ///< Bit in the containing register.
            std::uint32_t bitResult = 0;                 ///< Sign-extended result on the taken TBNZ path.
            ByteAction vectorScan = ByteAction::None;    ///< Check a vector before advancing a byte scan.
            bool saveResult = false;                     ///< The result must survive guest moves.
            unsigned comparisonWidth = 0;                ///< TEST operand width.
            // Most blocks need only a few exits and constants. Recycle
            // their temporary storage together once Finish emits the tail.
            std::byte inlineStorage[512];                                                          ///< Inline space for the common case.
            std::pmr::monotonic_buffer_resource temporary{ inlineStorage, sizeof(inlineStorage) }; ///< Block-local storage.

            std::pmr::vector<CompareExit> compareExits{ &temporary }; ///< Signed and unsigned integer exits.
            std::pmr::vector<TestExit> testExits{ &temporary };       ///< TEST exits needing the result.
            std::optional<unsigned> deferredCompare;                  ///< CMP inputs available to reconstruct AF on the taken edge.
            Gp comparison;                                            ///< Integer result consumed by an adjacent JZ.
            std::pmr::vector<Link> decrementExits{ &temporary };      ///< Zero exits that preserve carry.
            std::pmr::vector<Link> equalExits{ &temporary };          ///< Taken paths that need the flags for equality.
            std::pmr::vector<Link> readyExits{ &temporary };          ///< Taken paths with complete flags and X30.
            std::pmr::vector<Link> floatExits{ &temporary };          ///< Taken paths that need FCMP converted.
            std::pmr::vector<Link> divideFaults{ &temporary };        ///< Divide errors before writing either guest result.
            std::pmr::vector<Link> links{ &temporary };               ///< Direct exits.
            bool anotherCall = false;                                 ///< The current call can leave the link on the stack.
            bool savedLink = false;                                   ///< X30 is still on the host stack between calls.
            Label savedMiss;                                          ///< A return mismatch with the caller link still stacked.
            Label returnMiss;                                         ///< Shared by invalidated and mismatched return addresses.
            std::pmr::vector<Check> checks{ &temporary };             ///< Return address literals.
            std::pmr::vector<Literal> literals{ &temporary };         ///< Rule data.
            int pending = 0;                                          ///< Deferred ESP displacement.
            unsigned moves = 0;                                       ///< Operations in the current stack run.
            guest::Address firstMove = 0;                             ///< First merged adjustment.
            guest::Address lastMove = 0;                              ///< Last merged adjustment.

            /// @param part Change to record for the current instruction.
            void Annotate(TranslationStage part)
            {
                const auto at = decoded[index].Address;
                block.Changes.emplace_back(part, at, at);
            }

            /// @param start First byte.
            /// @param part Profiled responsibility.
            void Span(std::uint32_t start, CodePart part)
            {
                if (record && start < Position())
                {
                    block.Spans.push_back({ start, Position(), part });
                }
            }

            /// @param out Register receiving a 32-bit constant.
            /// @param value Immediate operand or address displacement.
            void LoadWord(Gp out, std::uint32_t value)
            {
                // MOVZ, MOVN and ORR cover the single-instruction cases.
                // A literal occupies the same space as MOVZ plus MOVK.
                const auto high = value >> 16;
                const auto low = value & 0xffffu;
                if (low && high && low != 0xffff && high != 0xffff && !arm::Utils::is_logical_imm(value, 32))
                    a.ldr(out, AddConstant(std::as_bytes(std::span(&value, 1)), 4));
                else
                    a.mov(out, value);
            }

            /// Adds a wrapping byte displacement. W14 is scratch.
            /// @param out Destination.
            /// @param from Guest base offset.
            /// @param delta Signed displacement.
            void Offset(Gp out, Gp from, std::int32_t delta)
            {
                if (from.is_zr())
                {
                    LoadWord(out, std::uint32_t(delta));
                }
                else if (!delta)
                {
                    if (from.id() != out.id())
                    {
                        a.mov(out, from);
                    }
                }
                else if (delta > 0 && arm::Utils::is_add_sub_imm(std::uint32_t(delta)))
                {
                    a.add(out, from, delta);
                }
                else if (delta < 0 && arm::Utils::is_add_sub_imm(0u - std::uint32_t(delta)))
                {
                    a.sub(out, from, 0u - std::uint32_t(delta));
                }
                else
                {
                    LoadWord(w14, std::uint32_t(delta));
                    a.add(out, from, w14);
                }
            }

            /// @param page Absolute guest address used as a base. Its low
            /// word remains the guest offset even with arena relocation.
            void GlobalBase(std::uint32_t page)
            {
                if (globalAddress != page)
                {
                    if (arm::Utils::is_add_sub_imm(page))
                        a.add(Target.x(), Base, page);
                    else
                    {
                        LoadWord(Target, page);
                        if (based)
                            a.add(Target.x(), Base, Target.x());
                    }
                    globalAddress = page;
                }
            }

            /// Forms the wrapped i386 offset, before segment and arena relocation.
            /// @param out Destination word, possibly one of the input registers.
            /// @param op Guest memory operand.
            void EffectiveOffset(Gp out, const ZydisDecodedOperand& op)
            {
                const auto& m = op.mem;
                Gp base = Register(m.base);
                if (m.index != ZYDIS_REGISTER_NONE)
                {
                    const auto shift = lsl(std::countr_zero(std::max(1u, unsigned(m.scale))));
                    if (base.is_zr() && m.disp.value && decoded[index].Instruction.address_width == 32)
                    {
                        // [index * scale + constant] fits a shifted ADD. Keep
                        // the addition in W registers for guest wraparound.
                        const auto displacement = std::uint32_t(m.disp.value);
                        const auto& ins = decoded[index];
                        if (block.T2 && !block.Debug && !ins.IsBarrier() && !ins.Ruled && (!based || globalAddress == displacement || arm::Utils::is_add_sub_imm(displacement)))
                        {
                            GlobalBase(displacement);
                            base = Target;
                        }
                        else
                        {
                            LoadWord(w14, displacement);
                            base = w14;
                        }
                        a.add(out, base, Register(m.index), shift);
                        return;
                    }
                    a.add(out, base, Register(m.index), shift);
                    base = out;
                }
                Offset(out, base, static_cast<std::int32_t>(m.disp.value));
                if (decoded[index].Instruction.address_width == 16)
                {
                    a.uxth(out, out);
                }
            }

            /// @param op Guest memory operand.
            /// @return Host address in X13 with the wrapped offset in its low word.
            Mem Memory(const ZydisDecodedOperand& op)
            {
                EffectiveOffset(w13, op);
                if (op.mem.segment == ZYDIS_REGISTER_FS)
                {
                    a.ldr(w14, Field(offsetof(ThreadContext, KPCR)));
                    a.add(w13, w13, w14);
                }
                if (based)
                {
                    a.add(x13, Base, x13);
                }
                return ptr(x13);
            }

            /// @param offset Byte offset from a base register.
            /// @param bytes Size of the load or store.
            /// @return Whether a signed unscaled or unsigned scaled displacement fits.
            static bool FitsOffset(std::int32_t offset, unsigned bytes)
            {
                return (offset >= -256 && offset <= 255) || (offset >= 0 && unsigned(offset) % bytes == 0 && unsigned(offset) / bytes < 4096);
            }

            /// @param first Guest address of the first byte written.
            /// @param bytes Size of the absolute write or merged span.
            /// @return Whether the XBE reservation excludes write tracking.
            bool PrivateWrite(std::uint32_t first, unsigned bytes) const
            {
                // A register bit index can select a different word.
                const auto opcode = decoded[index].Instruction.mnemonic;
                return opcode != ZYDIS_MNEMONIC_BTS && opcode != ZYDIS_MNEMONIC_BTR && opcode != ZYDIS_MNEMONIC_BTC &&
                       first >= image.GetBaseAddress() && std::uint64_t(first - image.GetBaseAddress()) + bytes <= image.GetImageSize();
            }

            /// @param op Absolute memory operand.
            /// @param store Whether the access needs a write mark.
            /// @return A displacement from a cached page or the full address
            /// for unaligned, crossing or grouped accesses.
            Mem Global(const ZydisDecodedOperand& op, bool store)
            {
                constexpr unsigned mask = (1u << guest::WriteMarks::PageShift) - 1;
                const auto address = std::uint32_t(op.mem.disp.value);
                const auto page = address & ~mask;
                const auto offset = address & mask;
                const auto& ins = decoded[index];
                if (!block.T2 || block.Debug || ins.IsBarrier() || ins.Ruled || (store && marks.Mark == WritePlan::Kind::Span) ||
                    !FitsOffset(offset, op.size / 8) || offset + op.size / 8 > mask + 1)
                    return Memory(op);

                // A scaled offset reaches up to 4095 elements. Only tracked
                // stores need X17 on the exact guest page for MarkPage.
                if (globalAddress && address >= *globalAddress && page != *globalAddress)
                {
                    const auto delta = address - *globalAddress;
                    const unsigned bytes = op.size / 8;
                    if (delta < 4096 * bytes && FitsOffset(delta, bytes) && (!store || PrivateWrite(address, bytes)))
                        return ptr(Target.x(), delta);
                }
                GlobalBase(page);
                return ptr(Target.x(), offset);
            }

            ZydisRegister fieldBase = ZYDIS_REGISTER_NONE; ///< Guest register relocated into X15 for adjacent fields.

            /// @param ins Instruction just emitted, possibly the load that established X15.
            /// @return Whether the relocated base survived, including a write to a partial register.
            bool KeepsFieldBase(const DecodedInstruction& ins) const
            {
                if (!PreservesLinks(ins))
                    return false;
                for (unsigned n = 0; n < ins.Instruction.operand_count; ++n)
                {
                    const auto& arg = ins.Operands[n];
                    if (arg.type == ZYDIS_OPERAND_TYPE_REGISTER && (arg.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
                        ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, arg.reg.value) == fieldBase)
                        return false;
                }
                return true;
            }

            unsigned offsetAfter = 0; ///< First instruction after a MOV that formed a guest offset in W13.

            /// @param op Memory or LEA operand.
            /// @return Whether W13 still holds this exact wrapping guest address.
            bool ReuseOffset(const ZydisDecodedOperand& op) const
            {
                if (!offsetAfter || index - offsetAfter > 2)
                    return false;
                const auto& ins = decoded[index];
                const auto& m = op.mem;
                const auto& loaded = decoded[offsetAfter - 1].Operands[1].mem;
                const auto operation = ins.Instruction.mnemonic;
                if (operation != ZYDIS_MNEMONIC_MOV && operation != ZYDIS_MNEMONIC_LEA && operation != ZYDIS_MNEMONIC_XOR)
                    return false;
                if (ins.IsBarrier() || ins.Ruled || ins.Instruction.address_width != 32 || m.segment == ZYDIS_REGISTER_FS ||
                    m.base != loaded.base || m.index != loaded.index || m.scale != loaded.scale || m.disp.value != loaded.disp.value)
                    return false;

                // Only cross register operations whose lowering leaves W13
                // and both address inputs untouched. Memory is read afresh.
                for (unsigned i = offsetAfter; i < index; ++i)
                {
                    const auto& step = decoded[i];
                    switch (step.Instruction.mnemonic)
                    {
                    case ZYDIS_MNEMONIC_ADD:
                    case ZYDIS_MNEMONIC_SUB:
                    case ZYDIS_MNEMONIC_XOR:
                    case ZYDIS_MNEMONIC_AND:
                    case ZYDIS_MNEMONIC_OR:
                    case ZYDIS_MNEMONIC_TEST:
                    case ZYDIS_MNEMONIC_CMP:
                        break;
                    default:
                        return false;
                    }
                    const auto& dst = step.Operands[0];
                    if (step.IsBarrier() || step.Ruled || dst.type != ZYDIS_OPERAND_TYPE_REGISTER || dst.size != 32 ||
                        dst.reg.value == m.base || dst.reg.value == m.index || step.Operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY)
                        return false;
                }
                return true;
            }

            /// @param op Operand accessed by a single load or store.
            /// @param store Whether the access needs a write mark.
            /// @return A direct address where possible, otherwise a wrapped offset in W13.
            /// @note A positive field displacement below 64 KB can only
            /// wrap into the area below bKRNL's UserBase. BLACK has no data
            /// there. Require a guard above 4 GB so these accesses still fault.
            Mem Access(const ZydisDecodedOperand& op, bool store = false)
            {
                const auto& m = op.mem;
                if (m.index == ZYDIS_REGISTER_NONE && m.segment != ZYDIS_REGISTER_FS && decoded[index].Instruction.address_width == 32)
                {
                    if (m.base == ZYDIS_REGISTER_NONE)
                        return Global(op, store);
                    const Gp base = Register(m.base).x();
                    if (!m.disp.value)
                        return based ? ptr(Base, base) : ptr(base);
                    if (FitsOffset(m.disp.value, op.size / 8))
                    {
                        const bool frame = m.base == ZYDIS_REGISTER_EBP && framePointer;
                        const bool field = (based || directFields) && m.disp.value > 0 && std::uint64_t(m.disp.value) < guest::Arena::FieldLimit;
                        // When the span starts at the base, Mark already
                        // has its address. For one positive field, postpone
                        // the exact address until the region needs marking.
                        const bool span = marks.Mark == WritePlan::Kind::Span && marks.First == 0;
                        const bool near = marks.Mark == WritePlan::Kind::Own && m.disp.value > 0 &&
                                          std::uint64_t(m.disp.value) + op.size / 8 <= (1u << guest::WriteMarks::PageShift);
                        if (m.base == ZYDIS_REGISTER_ESP || ((field || frame) && (!store || marks.Mark == WritePlan::Kind::Later || span || near)))
                        {
                            if (!based)
                                return ptr(base, m.disp.value);
                            // The arena base is 4 GB aligned. X15's low word
                            // is still the guest address for write tracking.
                            // A lone tracked store already needs the exact
                            // address. Only displace it off an existing base.
                            const bool reuse = !store || m.base == ZYDIS_REGISTER_ESP || !near || fieldBase == m.base;
                            if (reuse && block.T2 && !block.Debug && !loopBody.is_valid() && !guarded && PreservesLinks(decoded[index]))
                            {
                                if (fieldBase != m.base)
                                {
                                    a.add(x15, Base, base);
                                    fieldBase = m.base;
                                }
                                return ptr(x15, m.disp.value);
                            }
                        }
                    }
                }
                if (m.segment == ZYDIS_REGISTER_FS)
                    return Memory(op);
                if (!ReuseOffset(op))
                    EffectiveOffset(w13, op);
                const auto& ins = decoded[index];
                const auto& dst = ins.Operands[0];
                if (!store && ins.Instruction.mnemonic == ZYDIS_MNEMONIC_MOV && dst.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    dst.size == 32 && dst.reg.value != m.base && dst.reg.value != m.index && ins.Instruction.address_width == 32 &&
                    block.T2 && !block.Debug && !ins.IsBarrier() && !ins.Ruled)
                    offsetAfter = index + 1;
                return based ? ptr(Base, x13) : ptr(x13);
            }

            /// Marks the guest offset used by a single store, including a direct register base.
            /// @param op Original memory operand.
            /// @param address Address returned by Access or Memory.
            void Mark(const ZydisDecodedOperand& op, const Mem& address)
            {
                // Image::Map owns the whole XBE. Machine::TrackWrites can
                // only observe reservations in guest::Memory, even when
                // image sections are unloaded and loaded again.
                if (block.T2 && !block.Debug && op.mem.base == ZYDIS_REGISTER_NONE && op.mem.index == ZYDIS_REGISTER_NONE &&
                    op.mem.segment != ZYDIS_REGISTER_FS && decoded[index].Instruction.address_width == 32)
                {
                    const bool span = marks.Mark == WritePlan::Kind::Span;
                    const auto first = std::uint32_t(span ? marks.First : op.mem.disp.value);
                    const auto bytes = span ? marks.Size : op.size / 8;
                    if (PrivateWrite(first, bytes))
                        return;
                }
                // Global checked that the entire store fits in this page.
                if (address.base_id() == Target.id() && marks.Mark == WritePlan::Kind::Own)
                {
                    const auto start = Position();
                    MarkPage(Target.x());
                    Span(start, CodePart::WriteMarks);
                    return;
                }
                Mark(op, address.has_index() ? w(address.index_id()) : x(address.base_id()), std::uint32_t(address.offset()));
            }

            /// @param offset A zero-extended guest offset (W) or a host address
            /// (X) whose upper word can contain the arena base.
            /// @param bytes Length of a span, or one if only the first page needs a mark.
            /// @param field Positive field offset with field + bytes at most one guest page.
            void MarkPage(Gp offset, unsigned bytes = 1, unsigned field = 0)
            {
                // Most object stores miss bRunner's physical-memory watch.
                // The top three bits select a hint at Pages[-1 - region].
                // Test it at run time so existing blocks see new watches.
                const auto done = a.new_label();
                a.mvn(w14, offset.w(), lsr(guest::WriteMarks::RegionShift));
                a.ldrb(w14, ptr(Pages, w14, sxtw(0)));
                a.cbz(w14, done);
                if (field)
                {
                    a.add(w13, offset.w(), field);
                    offset = w13;
                }
                a.lsr(w14, offset.w(), guest::WriteMarks::PageShift);
                if (bytes > 1)
                {
                    a.add(w13, offset.w(), bytes - 1);
                    a.lsr(w13, w13, guest::WriteMarks::PageShift);
                }
                // One release fence publishes all guest writes before
                // either byte becomes visible to the write watcher.
                a.dmb(Predicate::DB::kISH);
                a.strb(Written, ptr(Pages, x14));
                if (bytes > 1)
                    a.strb(Written, ptr(Pages, x13));
                a.bind(done);
            }

            /// Publishes both ends of a guest write after the data store.
            /// @param op Original memory operand.
            /// @param offset Guest offset (W) or relocated address (X), as in MarkPage.
            /// @param field Encoded displacement of a single direct field store.
            void Mark(const ZydisDecodedOperand& op, Gp offset = x13, unsigned field = 0)
            {
                if (op.mem.base == ZYDIS_REGISTER_ESP || marks.Mark == WritePlan::Kind::Later)
                {
                    return;
                }
                const auto start = Position();
                unsigned bytes = op.size / 8;
                if (marks.Mark == WritePlan::Kind::Span)
                {
                    const auto delta = std::uint32_t(marks.First) - std::uint32_t(op.mem.disp.value);
                    // WritePlan keeps the base unchanged through the last
                    // store. A group starting at [base] already has its offset.
                    if (marks.First == 0 && op.mem.base != ZYDIS_REGISTER_NONE && op.mem.index == ZYDIS_REGISTER_NONE)
                        offset = Register(op.mem.base);
                    else if (delta)
                    {
                        Offset(w13, offset.w(), std::int32_t(delta));
                        offset = w13;
                    }
                    bytes = marks.Size;
                    field = 0;
                }
                // Naturally aligned array entries cannot span two pages.
                const bool aligned = op.mem.base == ZYDIS_REGISTER_NONE && op.mem.segment != ZYDIS_REGISTER_FS && std::has_single_bit(bytes) &&
                                     op.mem.scale >= bytes && (op.mem.disp.value & (bytes - 1)) == 0;
                if (marks.Mark == WritePlan::Kind::Own && (aligned || decoded[index].Instruction.mnemonic == ZYDIS_MNEMONIC_MOVAPS))
                    bytes = 1;
                MarkPage(offset, bytes, field);
                Span(start, CodePart::WriteMarks);
            }

            /// @param out Destination word.
            /// @param mem Host address.
            /// @param bits Width in bits.
            void Load(Gp out, Mem mem, unsigned bits)
            {
                if (bits == 8)
                {
                    a.ldrb(out, mem);
                }
                else if (bits == 16)
                {
                    a.ldrh(out, mem);
                }
                else
                {
                    a.ldr(out, mem);
                }
            }

            /// @param value Source word.
            /// @param mem Host address.
            /// @param bits Width in bits.
            void Store(Gp value, Mem mem, unsigned bits)
            {
                if (bits == 8)
                {
                    a.strb(value, mem);
                }
                else if (bits == 16)
                {
                    a.strh(value, mem);
                }
                else
                {
                    a.str(value, mem);
                }
            }

            /// @param op Source.
            /// @param out Scratch for narrow operands, constants and loads.
            /// @return Zero-extended source, possibly its original register.
            Gp Read(const ZydisDecodedOperand& op, Gp out)
            {
                if (op.type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    if (op.size == 32)
                    {
                        return Register(op.reg.value);
                    }
                    a.ubfx(out, Register(op.reg.value), ShiftOf(op.reg.value), op.size);
                }
                else if (op.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    Load(out, Access(op), op.size);
                }
                else
                {
                    const auto value = std::uint32_t(op.imm.value.u);
                    if (!value)
                        return wzr;
                    LoadWord(out, value);
                }
                return out;
            }

            /// @param op Destination, preserving any untouched register bits.
            /// @param value Result.
            void Write(const ZydisDecodedOperand& op, Gp value)
            {
                if (op.type == ZYDIS_OPERAND_TYPE_MEMORY)
                {
                    const auto address = Access(op, true);
                    Store(value, address, op.size);
                    Mark(op, address);
                }
                else if (op.size == 32)
                {
                    if (Register(op.reg.value).id() != value.id())
                    {
                        a.mov(Register(op.reg.value), value);
                    }
                }
                else
                {
                    a.bfi(Register(op.reg.value), value, ShiftOf(op.reg.value), op.size);
                }
            }

            /// @param ins Instruction at a potential stack merge boundary.
            /// @return Whether it can consume a pending stack adjustment.
            bool CanMergeStack(const DecodedInstruction& ins) const
            {
                if (!block.T2 || block.Debug || ins.IsBarrier() || ins.Ruled)
                    return false;
                const auto op = ins.Instruction.mnemonic;
                const auto& first = ins.Operands[0];
                const bool simple = first.type == ZYDIS_OPERAND_TYPE_IMMEDIATE || (first.type == ZYDIS_OPERAND_TYPE_REGISTER && first.reg.value != ZYDIS_REGISTER_ESP);
                return simple && (op == ZYDIS_MNEMONIC_PUSH || op == ZYDIS_MNEMONIC_POP || op == ZYDIS_MNEMONIC_CALL);
            }

            /// @return Whether this access must commit ESP before the next instruction.
            bool EndsStackRun() const
            {
                return decoded[index].Instruction.mnemonic == ZYDIS_MNEMONIC_CALL || index + 1 == decoded.size() || !CanMergeStack(decoded[index + 1]);
            }

            /// Commits a sequence of pushes and pops as one ESP adjustment.
            /// @param committed The last access already updated ESP by indexed addressing.
            void FlushStack(bool committed = false)
            {
                if (!moves)
                {
                    return;
                }
                if (!committed)
                    Offset(ESP, ESP, pending);
                const unsigned merged = moves - (pending != 0);
                if (merged)
                {
                    block.Changes.emplace_back(TranslationStage::StackMerge, firstMove, lastMove);
                    assembled.MergedStackMoves += merged;
                }
                moves = 0;
                pending = 0;
            }

            /// @param delta Signed stack adjustment.
            /// @param committed Whether the load or store wrote back ESP.
            void Adjust(int delta, bool committed = false)
            {
                lastMove = decoded[index].Address;
                if (!moves++)
                {
                    firstMove = lastMove;
                }
                pending += delta;
                if (!block.T2 || committed)
                    FlushStack(committed);
            }

            /// @param delta Displacement relative to logical ESP.
            /// @return The host address of a guest stack slot.
            Mem Stack(int delta)
            {
                if (!based && FitsOffset(pending + delta, 4))
                {
                    return ptr(ESP.x(), pending + delta);
                }
                if (pending + delta == 0)
                    return ptr(Base, ESP.x());
                Offset(w13, ESP, pending + delta);
                return ptr(Base, x13);
            }

            /// @param value Guest word to push.
            void Push(Gp value)
            {
                // PUSH ESP stores the old value. Otherwise the final push can
                // use the updated ESP as the arena index or write it back.
                const int offset = pending - 4;
                const bool commit = value.id() != ESP.id() && (based || (offset >= -256 && offset <= 255)) && EndsStackRun();
                if (commit && based)
                {
                    Offset(ESP, ESP, offset);
                    a.str(value, ptr(Base, ESP.x()));
                }
                else if (commit)
                    a.str(value, ptr_pre(ESP.x(), offset));
                else
                    a.str(value, Stack(-4));
                Adjust(-4, commit);
            }

            /// Index of the second guest access encoded by a paired stack operation.
            unsigned pairedStack = 0;

            /// @return The stack base shared by consecutive paired register accesses.
            Gp StackBase()
            {
                if (!based)
                    return ESP.x();
                // A pair only touches guest registers other than ESP. X13 therefore
                // survives to the next pair as long as the stack run stays open.
                if (!moves || !pairedStack || pairedStack + 1 != index)
                    a.add(x13, Base, ESP.x());
                return x13;
            }

            /// Combines adjacent register saves or restores in the unobserved part of a stack run.
            /// @param push True for a descending pair of stores.
            /// @return Whether this instruction belongs to a pair.
            bool StackPair(bool push)
            {
                const int step = push ? -4 : 4;
                if (pairedStack && pairedStack == index)
                {
                    Adjust(step);
                    return true;
                }
                if (index + 1 >= decoded.size() || nextRewrite || rewrite.Kind != StackForwarding::Rewrite::None)
                    return false;
                const auto& first = decoded[index];
                const auto& second = decoded[index + 1];
                if (second.Instruction.mnemonic != first.Instruction.mnemonic || !CanMergeStack(first) || !CanMergeStack(second) ||
                    first.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER || second.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER || second.Instruction.operand_width != 32)
                    return false;
                const auto left = Register(first.Operands[0].reg.value);
                const auto right = Register(second.Operands[0].reg.value);
                const int displacement = push ? pending - 8 : pending;
                // LDP with the same destination twice is constrained unpredictable.
                if ((!push && left.id() == right.id()) || displacement < -256 || displacement > 252)
                    return false;
                const auto slot = ptr(StackBase(), displacement);
                if (push)
                    a.stp(right, left, slot);
                else
                    a.ldp(left, right, slot);
                pairedStack = index + 1;
                Adjust(step);
                return true;
            }

            /// A final POP and near RET consume adjacent stack words. The
            /// return address must still reach the caller in X17.
            /// @param result Register restored by POP.
            /// @return Whether POP consumed the return address and committed ESP.
            bool PopReturn(Gp result)
            {
                if (index + 1 >= decoded.size() || !CanMergeStack(decoded[index]))
                    return false;
                const auto& next = decoded[index + 1];
                const auto& ret = next.Instruction;
                if (next.IsBarrier() || next.Ruled || ret.mnemonic != ZYDIS_MNEMONIC_RET || ret.meta.branch_type != ZYDIS_BRANCH_TYPE_NEAR || ret.operand_width != 32)
                    return false;
                const int advance = 8 + (ret.operand_count_visible ? std::uint16_t(next.Operands[0].imm.value.u) : 0);
                if (!based && !pending && advance <= 252 && !(advance & 3))
                    a.ldp(result, Target, ptr_post(ESP.x(), advance));
                else
                {
                    if (pending < -256 || pending > 252)
                        return false;
                    a.ldp(result, Target, ptr(StackBase(), pending));
                    Offset(ESP, ESP, pending + advance);
                }
                Adjust(4, true);
                returnReady = true;
                return true;
            }

            /// Restores the register convention before another block or observer.
            void Flush()
            {
                FlushStack();
                NormalizeFP();
            }

            /// @param op Guest destination resolved before changing the stack.
            void LoadTarget(const ZydisDecodedOperand& op)
            {
                const auto source = Read(op, Target);
                if (source.id() != Target.id())
                    a.mov(Target, source);
            }

            /// @param op Call target, direct or indirect.
            void Call(const ZydisDecodedOperand& op)
            {
                framePointer = false;
                const auto next = decoded[index].GetNextAddress();
                const bool direct = op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
                if (!direct)
                {
                    LoadTarget(op);
                }
                // Retirement changes the return check but never the address
                // that an in-flight call must push onto the guest stack.
                const auto original = a.new_label();
                a.ldr(w8, ptr(original));
                Push(w8);
                Flush();
                // BLR supplies this call's continuation. Only the previous
                // link needs to be spilled, so leaf functions return directly.
                if (!savedLink)
                    a.str(x30, ptr_pre(sp, -16));
                if (direct)
                {
                    Direct(next + std::uint32_t(op.imm.value.s), true);
                }
                else
                {
                    const auto lookup = Position();
                    LookUp(a, true);
                    Span(lookup, CodePart::IndirectLookup);
                }
                // A series of calls shares the outer link. A mismatch must
                // release it before resuming at an arbitrary guest address.
                savedLink = anotherCall;
                if (!savedLink)
                    a.ldr(x30, ptr_post(sp, 16));
                else if (!savedMiss.is_valid())
                    savedMiss = a.new_label();
                const auto start = Position();
                if (checks.empty())
                    returnMiss = a.new_label();
                const Label slot = a.new_label();
                checks.push_back({ slot, original, next });
                // The aligned check is either the original fallthrough or
                // the retirement sentinel. A match publishes no new state.
                a.ldr(w16, ptr(slot));
                a.cmp(Target, w16);
                a.b_ne(savedLink ? savedMiss : returnMiss);
                Span(start, CodePart::ReturnCheck);
            }

            /// @param value Result truncated to the operand width.
            /// @param bits Operation width.
            void ResultFlags(Gp value, unsigned bits)
            {
                comparisonWidth = bits;
                comparison = value;
                if (saveResult && value.id() != FlagResult.id())
                {
                    a.mov(FlagResult, value);
                    comparison = FlagResult;
                }
                if (flagsLive & (ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_AF))
                    StoreResult(value, bits, flagsLive & ZYDIS_CPUFLAG_SF);
            }

            /// @param value Result to use for zero and parity.
            /// @param bits Operand width.
            /// @param sign Whether to retain the sign of a narrow result.
            void StoreResult(Gp value, unsigned bits, bool sign)
            {
                // A W-register write clears the high correction bits. CMP
                // and TEST already produce W28, so no extra copy is needed.
                if (bits < 32 && sign)
                    a.sbfx(FlagResult, value, 0, bits);
                else if (value.id() != FlagResult.id())
                    a.mov(FlagResult, value);
            }

            /// Adds or subtracts into W10. A 64-bit result retains carry or borrow
            /// at bit 8, 16 or 32, including for ADC and SBB.
            /// @param left First unsigned operand.
            /// @param right Second operand.
            /// @param bits Width.
            /// @param sub Subtract the right operand.
            /// @param carry Include CF in the result.
            /// @param keep Preserve CF for INC and DEC.
            void Arithmetic(Gp left, Gp right, unsigned bits, bool sub, bool carry = false, bool keep = false)
            {
                if (sub)
                {
                    a.sub(x10, left.x(), right.x());
                }
                else
                {
                    a.add(x10, left.x(), right.x());
                }
                if (carry)
                {
                    a.ubfx(w11, CV, CarryBit, 1);
                    if (sub)
                    {
                        a.sub(x10, x10, x11);
                    }
                    else
                    {
                        a.add(x10, x10, x11);
                    }
                }
                if (!keep && (flagsLive & ZYDIS_CPUFLAG_CF))
                {
                    // Align the first bit outside the result with C. The
                    // instruction defines OF as well, so V need not survive.
                    if (bits == 32)
                        a.lsr(CV.x(), x10, 32 - CarryBit);
                    else
                        a.lsl(CV, w10, CarryBit - bits);
                }
                if (keep)
                {
                    // INC overflows on a transition to negative, DEC on a
                    // transition to positive. The addend 1 contributes no AF bit.
                    if (flagsLive & ZYDIS_CPUFLAG_AF)
                        a.mov(Auxiliary, left);
                    if (flagsLive & ZYDIS_CPUFLAG_OF)
                        a.bic(w12, sub ? left : w10, sub ? w10 : left);
                }
                else if (flagsLive & (ZYDIS_CPUFLAG_OF | ZYDIS_CPUFLAG_AF))
                {
                    a.eor(Auxiliary, left, right);
                    if (flagsLive & ZYDIS_CPUFLAG_OF)
                    {
                        a.eor(w12, left, w10);
                        if (sub)
                            a.and_(w12, w12, Auxiliary);
                        else
                            a.bic(w12, w12, Auxiliary);
                    }
                }
                if (flagsLive & ZYDIS_CPUFLAG_OF)
                {
                    a.lsr(w12, w12, bits - 1);
                    a.bfi(CV, w12, OverflowBit, 1);
                }
                // Sign extension already truncates the result. Only a zero
                // test without SF needs a separate unsigned extraction.
                if (bits < 32 && (flagsLive & ZYDIS_CPUFLAG_ZF) && !(flagsLive & ZYDIS_CPUFLAG_SF))
                {
                    a.ubfx(FlagResult, w10, 0, bits);
                    ResultFlags(FlagResult, bits);
                    return;
                }
                ResultFlags(w10, bits);
            }

            /// @param code Low four bits of a condition opcode.
            /// @return Register and bit for the even condition of this pair.
            std::pair<Gp, unsigned> ConditionBit(unsigned code)
            {
                switch (code & 14)
                {
                case 0:
                    return { CV, OverflowBit };
                case 2:
                    return { CV, CarryBit };
                case 4:
                    a.cmp(FlagResult, 0);
                    a.cset(w12, CondCode::kEQ);
                    return { w12, 0 };
                case 6:
                    a.cmp(FlagResult, 0);
                    a.cset(w12, CondCode::kEQ);
                    a.orr(w12, w12, CV, lsr(CarryBit));
                    return { w12, 0 };
                case 8:
                    a.eor(x12, FlagResult.x(), FlagResult.x(), lsr(32));
                    return { w12, 31 };
                case 10:
                    PackParity(a);
                    return { Flags, 2 };
                default:
                    a.eor(x12, FlagResult.x(), FlagResult.x(), lsl(32));
                    a.eor(x12, x12, CV.x(), lsl(63 - OverflowBit));
                    if ((code & 14) == 14)
                    {
                        a.cmp(FlagResult, 0);
                        a.csinv(x12, x12, xzr, CondCode::kNE);
                    }
                    return { x12, 63 };
                }
            }

            /// @param code Low four bits of a condition opcode.
            /// @param out Destination word.
            /// @return A zero or one in the destination.
            Gp Condition(unsigned code, Gp out = w12)
            {
                if ((code & 14) == 4)
                {
                    a.cmp(FlagResult, 0);
                    a.cset(out, code & 1 ? CondCode::kNE : CondCode::kEQ);
                    return out;
                }
                const auto [value, bit] = ConditionBit(code);
                a.ubfx(bit >= 32 ? out.x() : out, value, bit, 1);
                if (code & 1)
                {
                    a.eor(out, out, 1);
                }
                return out;
            }

            /// @param src Source of a CMOV immediately after a comparison.
            /// @return The value already loaded into W9 for a private stack
            /// slot, or a fresh load for other memory.
            Gp SelectValue(const ZydisDecodedOperand& src)
            {
                if (selection && decoded[index - 1].Instruction.mnemonic == ZYDIS_MNEMONIC_CMP && src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.size == 32 && src.mem.base == ZYDIS_REGISTER_ESP &&
                    src.mem.index == ZYDIS_REGISTER_NONE && src.mem.segment == ZYDIS_REGISTER_SS)
                {
                    const auto& rhs = decoded[index - 1].Operands[1];
                    if (rhs.type == ZYDIS_OPERAND_TYPE_MEMORY && rhs.size == src.size && rhs.mem.base == src.mem.base && rhs.mem.index == src.mem.index &&
                        rhs.mem.segment == src.mem.segment && rhs.mem.disp.value == src.mem.disp.value)
                        return w9;
                }
                return Read(src, w8);
            }

            /// @param out Word cleared by XOR before a comparison and SETcc.
            /// @return Whether the comparison can run before the clear. A
            /// memory fault or a read of any part of the word would expose it.
            bool ClearsForSet(Gp out) const
            {
                if (!block.T2 || block.Debug || index + 2 >= decoded.size() || decoded[index].IsBarrier() || decoded[index].Ruled)
                    return false;
                const auto& cmp = decoded[index + 1];
                const auto& set = decoded[index + 2];
                if (set.Instruction.meta.category != ZYDIS_CATEGORY_SETCC || set.IsBarrier() || set.Ruled ||
                    (cmp.Instruction.mnemonic != ZYDIS_MNEMONIC_CMP && cmp.Instruction.mnemonic != ZYDIS_MNEMONIC_TEST) || cmp.IsBarrier() || cmp.Ruled)
                    return false;
                const auto& byte = set.Operands[0];
                const auto& lhs = cmp.Operands[0];
                const auto& rhs = cmp.Operands[1];
                return byte.type == ZYDIS_OPERAND_TYPE_REGISTER && !ShiftOf(byte.reg.value) && Register(byte.reg.value).id() == out.id() &&
                       lhs.type == ZYDIS_OPERAND_TYPE_REGISTER && Register(lhs.reg.value).id() != out.id() &&
                       (rhs.type == ZYDIS_OPERAND_TYPE_IMMEDIATE || (rhs.type == ZYDIS_OPERAND_TYPE_REGISTER && Register(rhs.reg.value).id() != out.id()));
            }

            /// @param dst Destination byte of SETcc.
            /// @return Whether the next instruction zero-extends this same byte
            /// into its own parent register, exactly what CSET writes.
            bool ExtendsSet(const ZydisDecodedOperand& dst) const
            {
                if (dst.type != ZYDIS_OPERAND_TYPE_REGISTER || index + 1 == decoded.size())
                    return false;
                const auto& next = decoded[index + 1];
                return next.Instruction.mnemonic == ZYDIS_MNEMONIC_MOVZX && !next.IsBarrier() && !next.Ruled &&
                       next.Operands[0].size == 32 && next.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       next.Operands[1].reg.value == dst.reg.value && Register(next.Operands[0].reg.value).id() == Register(dst.reg.value).id();
            }

            /// @param op Instruction mnemonic.
            /// @param args Decoded operands.
            void Branch(ZydisMnemonic op, const ZydisDecodedOperand* args)
            {
                // An internal join keeps the same register assignment on
                // both paths. There is no block boundary to normalize.
                if (signCorrection || (selection && !directBranch))
                    return;
                Flush();
                const auto& ins = decoded[index];
                const auto next = ins.GetNextAddress();
                const auto taken = next + std::uint32_t(args[0].imm.value.s);
                if (loopBranch)
                {
                    const auto& previous = decoded[loopBranch->Source];
                    const auto operation = previous.Instruction.mnemonic;
                    const auto& operands = previous.Operands;
                    // Re-enter only while this very translation remains linked.
                    // A false loop condition forces NE even if the link matches.
                    const bool prepared = loopBody.is_valid();
                    if (!prepared)
                        LinkAddress(taken);
                    a.ldar(x14, ptr(x15));
                    if (!prepared)
                        a.adr(x16, startLabel);
                    a.ccmp(x14, x16, 0, loopBranch->Condition);
                    a.b_eq(prepared ? loopBody : startLabel);

                    // Recompute the flags on exit or invalidation, preserving
                    // X14 and X15 for a miss. Only DEC changed its operand.
                    if (operation == ZYDIS_MNEMONIC_DEC)
                    {
                        const auto reg = Register(operands[0].reg.value);
                        a.add(reg, reg, 1);
                    }
                    if (operation == ZYDIS_MNEMONIC_TEST)
                    {
                        const auto value = Read(operands[0], w8);
                        a.tst(value, value);
                        ClearLogicFlags(value);
                        StoreResult(value, operands[0].size, true);
                    }
                    else
                        WordArithmetic(operation, operands[0], operands[1], operation == ZYDIS_MNEMONIC_CMP ? ComparisonState::Inputs : ComparisonState::Fresh);
                    const auto done = a.new_label();
                    a.b(arm::negate_cond(loopBranch->Condition), done);
                    a.br(x14);
                    a.bind(done);
                    JumpTo(next);
                    return;
                }
                if (directBranch)
                {
                    if (selection)
                    {
                        a.b(*selection, CompareDestination(taken));
                        return;
                    }
                    if (signedTest != SignedTest::None || *directBranch == CondCode::kNE)
                    {
                        const auto target = a.new_label();
                        testExits.push_back({ target, taken, comparison, comparisonWidth, bitBranch ? bitResult : 0 });
                        if (signedTest == SignedTest::Negative)
                            a.tbnz(comparison, 31, target);
                        else if (signedTest == SignedTest::Nonnegative)
                            a.tbz(comparison, 31, target);
                        else if (signedTest == SignedTest::Compare)
                        {
                            // JLE and JG also need Z. A long branch over
                            // arbitrary rule output needs the wider B.cond.
                            a.cmp(comparison, 0);
                            a.b(*directBranch, target);
                        }
                        else if (bitBranch)
                            a.tbnz(comparison, testedBit, target);
                        else
                            a.cbnz(comparison, target);
                        return;
                    }
                    const bool equal = *directBranch == CondCode::kEQ;
                    const bool decrement = decoded[index - 1].Instruction.mnemonic == ZYDIS_MNEMONIC_DEC;
                    auto& exits = equal ? (decrement ? decrementExits : equalExits) : floatExits;
                    const Label target = Destination(exits, taken);
                    if (bitBranch)
                        a.tbz(comparison, testedBit, target);
                    else if (equal)
                        a.cbz(comparison, target);
                    else
                        a.b(*directBranch, target);
                    return;
                }
                // Leave the fallthrough contiguous. The last branch keeps
                // its inline taken path, as do exits with a stacked link.
                if (block.T2 && !block.Debug && !savedLink && index + 1 < decoded.size() &&
                    (nativeBranch || op == ZYDIS_MNEMONIC_JZ || op == ZYDIS_MNEMONIC_JNZ))
                {
                    const Label target = Destination(readyExits, taken);
                    if (nativeBranch)
                        a.b(*nativeBranch, target);
                    else if (op == ZYDIS_MNEMONIC_JZ)
                        a.cbz(FlagResult, target);
                    else
                        a.cbnz(FlagResult, target);
                    return;
                }
                const Label fall = a.new_label();
                if (nativeBranch)
                    a.b(arm::negate_cond(*nativeBranch), fall);
                else if (op == ZYDIS_MNEMONIC_JECXZ || op == ZYDIS_MNEMONIC_JCXZ)
                {
                    if (op == ZYDIS_MNEMONIC_JCXZ)
                    {
                        a.uxth(w8, w1);
                    }
                    a.cbnz(op == ZYDIS_MNEMONIC_JCXZ ? w8 : w1, fall);
                }
                else if (op == ZYDIS_MNEMONIC_LOOP || op == ZYDIS_MNEMONIC_LOOPE || op == ZYDIS_MNEMONIC_LOOPNE)
                {
                    a.sub(w1, w1, 1);
                    a.cbz(w1, fall);
                    if (op == ZYDIS_MNEMONIC_LOOPE)
                    {
                        a.cbnz(FlagResult, fall);
                    }
                    if (op == ZYDIS_MNEMONIC_LOOPNE)
                    {
                        a.cbz(FlagResult, fall);
                    }
                }
                else if (op == ZYDIS_MNEMONIC_JZ)
                    a.cbnz(FlagResult, fall);
                else if (op == ZYDIS_MNEMONIC_JNZ)
                    a.cbz(FlagResult, fall);
                else
                {
                    const auto [value, bit] = ConditionBit(ins.Instruction.opcode);
                    if (ins.Instruction.opcode & 1)
                    {
                        a.tbnz(value, bit, fall);
                    }
                    else
                    {
                        a.tbz(value, bit, fall);
                    }
                }
                // The fallthrough keeps the caller link stacked for its
                // next call. Only the taken edge leaves this sequence.
                if (savedLink)
                    a.ldr(x30, ptr_post(sp, 16));
                JumpTo(taken);
                a.bind(fall);
                if (index + 1 < decoded.size())
                    ended = false;
                else
                    JumpTo(next);
            }

            /// @param result Matching bit four in both operands represents AF=0.
            void ClearLogicFlags(Gp result)
            {
                if (flagsLive & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF))
                    a.mov(CV, wzr);
                if (flagsLive & ZYDIS_CPUFLAG_AF)
                    a.mov(Auxiliary, result);
            }

            /// @param value Zero-extended word with a known clear AF.
            /// Copy the result and mark AF clear in the same instruction.
            void StoreWordWithoutAF(Gp value)
            {
                a.orr(FlagResult.x(), value.x(), std::uint64_t{ 1 } << ClearAF);
            }

            /// @param value Zero-extended logical result.
            /// @param bits Guest operation width.
            void LogicResult(Gp value, unsigned bits)
            {
                if (bits == 32 && value.id() != FlagResult.id() && (flagsLive & ZYDIS_CPUFLAG_AF))
                {
                    if (flagsLive & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF))
                        a.mov(CV, wzr);
                    StoreWordWithoutAF(value);
                    ResultFlags(FlagResult, bits);
                    return;
                }
                ClearLogicFlags(value);
                ResultFlags(value, bits);
            }

            /// Shifts and bit scans replace the result without defining AF.
            /// @param result Next value of FlagResult.
            void PreserveAuxiliary(Gp result)
            {
                if (flagsLive & ZYDIS_CPUFLAG_AF)
                {
                    ReadAuxiliary(a, Auxiliary);
                    a.eor(Auxiliary, Auxiliary, result);
                }
            }

            /// @param result Shifted value.
            /// @param bits Guest operand width.
            void ShiftFlags(Gp result, unsigned bits)
            {
                if (flagsLive & (ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_ZF))
                {
                    PreserveAuxiliary(result);
                    ResultFlags(result, bits);
                }
            }

            /// @param live Output flags needed by the guest.
            /// @param subtract Native C means no borrow.
            /// @param preserve INC and DEC leave the incoming carry alone.
            void SaveCV(unsigned live, bool subtract, bool preserve = false)
            {
                const bool carry = live & ZYDIS_CPUFLAG_CF;
                const bool overflow = live & ZYDIS_CPUFLAG_OF;
                if (preserve && carry)
                {
                    if (overflow)
                    {
                        a.cset(w12, CondCode::kVS);
                        a.bfi(CV, w12, OverflowBit, 1);
                    }
                }
                else if (subtract && carry && !overflow)
                {
                    // A borrow mask already has CF in bit 29.
                    a.csetm(CV, CondCode::kCC);
                }
                else if (carry || overflow)
                {
                    a.mrs(CV.x(), Predicate::SysReg::kNZCV);
                    if (subtract && carry)
                        a.eor(CV, CV, 1u << CarryBit);
                }
            }

            /// What remains available when a comparison reaches an exit.
            enum class ComparisonState
            {
                Fresh,  ///< Read both operands.
                Inputs, ///< CCMP replaced NZCV but the loaded operands survive.
                Flags   ///< The forward exit still has both W28 and NZCV.
            };

            /// Performs full-width arithmetic directly in the destination. No part of
            /// NZCV crosses an observer. A linked loop consumes NZCV directly.
            /// @param op Arithmetic operation.
            /// @param dst Arithmetic destination or first comparison operand.
            /// @param src Second operand, unused for unary operations.
            /// @param state Use the original W8/W9 loads on either exit path,
            /// even if the memory operand has since changed.
            void WordArithmetic(ZydisMnemonic op, const ZydisDecodedOperand& dst, const ZydisDecodedOperand& src, ComparisonState state = ComparisonState::Fresh)
            {
                const bool resume = state != ComparisonState::Fresh;
                // Left-align narrow comparisons so SUBS produces the guest
                // sign, overflow, carry and zero for the actual operand width.
                const unsigned shift = 32 - dst.size;
                const auto input = [&](const ZydisDecodedOperand& arg, Gp scratch)
                {
                    // A scheduled move can use the scratch register that held
                    // a large constant. Recreate it only for that loop exit.
                    const bool reload = state == ComparisonState::Inputs && loopBranch->Source + 1u != index && arg.type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
                    if (resume && !reload)
                        return !shift && arg.type == ZYDIS_OPERAND_TYPE_REGISTER ? Register(arg.reg.value) : scratch;
                    if (!shift)
                        return Read(arg, scratch);
                    if (arg.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                        a.mov(scratch, std::uint32_t(arg.imm.value.u) << shift);
                    else
                    {
                        const bool low = arg.type == ZYDIS_OPERAND_TYPE_REGISTER && !ShiftOf(arg.reg.value);
                        a.lsl(scratch, low ? Register(arg.reg.value) : Read(arg, scratch), shift);
                    }
                    return scratch;
                };
                const unsigned live = resume ? ArithmeticFlags : flagsLive;
                const bool unary = op == ZYDIS_MNEMONIC_INC || op == ZYDIS_MNEMONIC_DEC;
                const bool negate = op == ZYDIS_MNEMONIC_NEG;
                const bool subtract = op != ZYDIS_MNEMONIC_ADD && op != ZYDIS_MNEMONIC_INC;
                // Keep the address fixed until the store. For a memory
                // destination W28 can hold both the result and the lazy flags.
                const bool store = op != ZYDIS_MNEMONIC_CMP && dst.type == ZYDIS_OPERAND_TYPE_MEMORY;
                const auto address = store ? Access(dst, true) : Mem{};
                if (store)
                    Load(w8, address, 32);
                const Gp result = store || op == ZYDIS_MNEMONIC_CMP ? FlagResult : Register(dst.reg.value);
                const bool shifted = !resume && shiftedAt && shiftedAt == index;
                Gp left = wzr;
                if (shifted)
                    left = Register(src.reg.value);
                else if (!resume && copySource && !negate)
                    left = w(*copySource);
                else if (!negate)
                    left = store ? w8 : input(dst, w8);
                // Adding or subtracting a multiple of 16 cannot carry or
                // borrow across bit four. Fold AF into the result copy.
                const bool clearAF = (live & ZYDIS_CPUFLAG_AF) && result.id() != FlagResult.id() &&
                                     (op == ZYDIS_MNEMONIC_ADD || op == ZYDIS_MNEMONIC_SUB) &&
                                     src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && !(src.imm.value.u & 15);
                const bool auxiliary = !clearAF && (live & ZYDIS_CPUFLAG_AF);
                const bool carry = !unary && (live & ZYDIS_CPUFLAG_CF);
                const bool overflow = live & ZYDIS_CPUFLAG_OF;
                const bool update = carry || overflow || loopBranch || selection;
                const std::uint32_t constant = src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? std::uint32_t(src.imm.value.u) : 1;
                // Adding the negated immediate produces the same result, NZV
                // and unsigned carry as subtraction for an encodable magnitude.
                const bool reverse = !shift && !negate && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && constant > 0x80000000u && arm::Utils::is_add_sub_imm(0u - constant);
                const bool immediate = unary || reverse || (!negate && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (!shift || !constant) && arm::Utils::is_add_sub_imm(constant));
                const auto emit = [&](auto right, auto... transform)
                {
                    // AF is bit four of left XOR right XOR result. Keep
                    // the first XOR and finish it only at a flag observer.
                    if (auxiliary && shift && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                    {
                        if (constant & 16)
                            a.mvn(Auxiliary, left, lsr(shift));
                        else
                            a.lsr(Auxiliary, left, shift);
                    }
                    else if (auxiliary && !shift)
                    {
                        if (!immediate)
                            a.eor(Auxiliary, left, right, transform...);
                        else if (constant & 16)
                            a.mvn(Auxiliary, left);
                        else
                            a.mov(Auxiliary, left);
                    }
                    if (state == ComparisonState::Flags)
                        return;
                    if (subtract != reverse)
                    {
                        if (update)
                            a.subs(result, left, right, transform...);
                        else
                            a.sub(result, left, right, transform...);
                    }
                    else if (update)
                        a.adds(result, left, right, transform...);
                    else
                        a.add(result, left, right, transform...);
                };
                if (shifted)
                    emit(shiftedInput, shiftedBy);
                else if (immediate)
                    emit(reverse ? 0u - constant : constant);
                else if (negate)
                    emit(copySource ? w(*copySource) : (store ? w8 : result));
                else if (shift && src.type != ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    // The shifted register form of SUBS aligns the second
                    // operand for free. Keep W9 unshifted on either exit.
                    const bool low = src.type == ZYDIS_OPERAND_TYPE_REGISTER && !ShiftOf(src.reg.value);
                    const auto right = low ? Register(src.reg.value) : resume ? w9
                                                                              : Read(src, w9);
                    // AF needs the opposite alignment. Fold that shift
                    // into EOR while the right operand is still unshifted.
                    if (auxiliary)
                        a.eor(Auxiliary, right, left, lsr(shift));
                    emit(right, lsl(shift));
                }
                else
                    emit(input(src, w9));
                SaveCV(live, subtract, unary);
                if (shift && (live & (ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_AF)))
                    a.asr(result, result, shift);
                if (store)
                {
                    Store(result, address, 32);
                    Mark(dst, address);
                }
                if (resume)
                    StoreResult(result, 32, true);
                else if (clearAF)
                {
                    StoreWordWithoutAF(result);
                    ResultFlags(FlagResult, 32);
                }
                else
                    ResultFlags(result, 32);
            }

            /// @param subtract Use inverted carry for a borrow.
            /// @param reg Full-width destination.
            /// @param src Register, immediate or memory addend.
            void WordCarry(bool subtract, ZydisRegister reg, const ZydisDecodedOperand& src)
            {
                const auto result = Register(reg);
                // SBB r,r produces -CF and preserves CF. Subtracting -1
                // with that borrow maps the mask to +1 or -1.
                if (subtract && !flagsLive && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && std::uint32_t(src.imm.value.u) == 0xffffffffu &&
                    block.T2 && !block.Debug && index && !decoded[index].IsBarrier() && !decoded[index].Ruled)
                {
                    const auto& prev = decoded[index - 1];
                    if (!prev.IsBarrier() && !prev.Ruled && prev.Instruction.mnemonic == ZYDIS_MNEMONIC_SBB &&
                        prev.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && prev.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                        prev.Operands[0].reg.value == reg && prev.Operands[1].reg.value == reg)
                    {
                        a.orr(result, result, 1);
                        return;
                    }
                }
                const auto rhs = Read(src, w9);
                if (flagsLive & ZYDIS_CPUFLAG_AF)
                    a.eor(Auxiliary, result, rhs);
                // An adjacent ADD or SUB already set C in the right sense.
                if (!selection)
                {
                    if (subtract)
                        a.eor(w12, CV, 1u << CarryBit);
                    a.msr(Predicate::SysReg::kNZCV, subtract ? x12 : CV.x());
                }
                const bool update = flagsLive & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF);
                if (subtract)
                {
                    if (update)
                        a.sbcs(result, result, rhs);
                    else
                        a.sbc(result, result, rhs);
                }
                else if (update)
                    a.adcs(result, result, rhs);
                else
                    a.adc(result, result, rhs);
                SaveCV(flagsLive, subtract);
                ResultFlags(result, 32);
            }

            /// SBB of a register with itself produces either zero or all ones.
            /// @param dst The register receiving the mask.
            void BorrowMask(const ZydisDecodedOperand& dst)
            {
                const auto result = dst.size == 32 ? Register(dst.reg.value) : w10;
                if (selection)
                {
                    // A mask immediately applied to a register is a select.
                    if (dst.size == 32 && index + 1 < decoded.size())
                    {
                        const auto& next = decoded[index + 1];
                        const auto& left = next.Operands[0];
                        const auto& right = next.Operands[1];
                        if (!next.IsBarrier() && !next.Ruled && next.Instruction.mnemonic == ZYDIS_MNEMONIC_AND &&
                            left.type == ZYDIS_OPERAND_TYPE_REGISTER && left.reg.value == dst.reg.value &&
                            right.type == ZYDIS_OPERAND_TYPE_REGISTER && right.reg.value != dst.reg.value)
                        {
                            pendingMask = true;
                            return;
                        }
                    }
                    a.csetm(result, *selection);
                }
                else
                {
                    // CF is unchanged. AF is the same borrow out of bit 3.
                    a.sbfx(result, CV, CarryBit, 1);
                    if (flagsLive & ZYDIS_CPUFLAG_AF)
                        a.mov(Auxiliary, wzr);
                    if (flagsLive & ZYDIS_CPUFLAG_OF)
                        a.bfc(CV, OverflowBit, 1);
                    ResultFlags(result, 32);
                }
                Write(dst, result);
            }

            /// @param input Value before the first instruction.
            /// @param consumer NOT after a decrement, or AND after NOT.
            /// @return Whether the second instruction can form the entire mask.
            bool DeferMask(Gp input, ZydisMnemonic consumer)
            {
                if (!block.T2 || block.Debug || index + 1 == decoded.size() || decoded[index].IsBarrier() || decoded[index].Ruled)
                    return false;
                const auto& next = decoded[index + 1];
                const auto& dst = next.Operands[0];
                const auto& src = next.Operands[1];
                if (next.IsBarrier() || next.Ruled || next.Instruction.mnemonic != consumer || dst.type != ZYDIS_OPERAND_TYPE_REGISTER ||
                    dst.reg.value != decoded[index].Operands[0].reg.value)
                    return false;
                if (consumer == ZYDIS_MNEMONIC_AND && (src.type != ZYDIS_OPERAND_TYPE_REGISTER || src.reg.value == dst.reg.value))
                    return false;
                complement = input.id();
                return true;
            }

            /// @param reg Destination of a full-width AND.
            /// @param mask Immediate operand of the AND.
            /// @return Whether the mask completes an extract or starts a field placement.
            bool MaskField(Gp reg, std::uint32_t mask)
            {
                if (shiftedAt && shiftedAt == index)
                {
                    const auto count = decoded[index - 1].Operands[1].imm.value.u & 31;
                    a.ubfx(reg, shiftedInput, count, std::countr_one(mask));
                    LogicResult(reg, 32);
                    return true;
                }
                if (!mask || !std::has_single_bit(mask + 1) || !block.T2 || block.Debug || index + 1 == decoded.size() ||
                    decoded[index].IsBarrier() || decoded[index].Ruled)
                    return false;
                const auto& next = decoded[index + 1];
                const auto& amount = next.Operands[1];
                if (next.Instruction.mnemonic != ZYDIS_MNEMONIC_SHL || next.IsBarrier() || next.Ruled ||
                    next.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER || next.Operands[0].reg.value != decoded[index].Operands[0].reg.value ||
                    amount.type != ZYDIS_OPERAND_TYPE_IMMEDIATE)
                    return false;
                const unsigned count = amount.imm.value.u & 31;
                if (!count || count + std::countr_one(mask) >= 32)
                    return false;
                // Keep SHL available for the sign-extension fold, which
                // also avoids recomputing the carry from a shifted value.
                if (index + 2 < decoded.size() && decoded[index + 2].Instruction.mnemonic == ZYDIS_MNEMONIC_SAR)
                    return false;
                shiftedAt = index + 1;
                shiftedInput = copySource ? w(*copySource) : reg;
                return true;
            }

            /// @param op Arithmetic, exchange or bit operation.
            /// @param args Operand pair. The memory address is formed before any writeback.
            void Binary(ZydisMnemonic op, const ZydisDecodedOperand* args)
            {
                const auto& dst = args[0];
                const auto& src = args[1];
                const unsigned bits = dst.size;
                const bool mem = dst.type == ZYDIS_OPERAND_TYPE_MEMORY;
                if (multiplyAdd)
                    return;
                if (complement)
                {
                    const auto input = w(*complement);
                    complement.reset();
                    const auto result = Register(dst.reg.value);
                    if (op == ZYDIS_MNEMONIC_NOT)
                        a.neg(result, input); // ~(x - 1) == -x
                    else
                    {
                        a.bic(result, Register(src.reg.value), input);
                        LogicResult(result, 32);
                    }
                    return;
                }
                if (op == ZYDIS_MNEMONIC_DEC && !flagsLive && !mem && bits == 32 &&
                    DeferMask(copySource ? w(*copySource) : Register(dst.reg.value), ZYDIS_MNEMONIC_NOT))
                    return;
                if (pendingMask)
                {
                    pendingMask = false;
                    const auto result = Register(dst.reg.value);
                    a.csel(result, Register(src.reg.value), wzr, CondCode::kCC);
                    LogicResult(result, 32);
                    return;
                }
                if (op == ZYDIS_MNEMONIC_SBB && !mem && src.type == ZYDIS_OPERAND_TYPE_REGISTER && dst.reg.value == src.reg.value)
                {
                    BorrowMask(dst);
                    return;
                }
                if (!mem && bits == 32 && (op == ZYDIS_MNEMONIC_ADC || op == ZYDIS_MNEMONIC_SBB))
                {
                    WordCarry(op == ZYDIS_MNEMONIC_SBB, dst.reg.value, src);
                    return;
                }
                if ((loopBranch || selection) && op == ZYDIS_MNEMONIC_TEST)
                {
                    const auto value = mem ? Read(dst, w8) : Register(dst.reg.value);
                    const unsigned shift = mem ? 0 : ShiftOf(dst.reg.value);
                    const auto tested = src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? std::uint32_t(src.imm.value.u) : 0xffffffffu;
                    const auto mask = (tested & (0xffffffffu >> (32 - bits))) << shift;
                    if (mask == 0xffffffffu)
                        a.tst(value, value);
                    else if (mask && arm::Utils::is_logical_imm(mask, 32))
                        a.tst(value, mask);
                    else
                    {
                        a.mov(w9, mask);
                        a.tst(value, w9);
                    }
                    return;
                }
                if (!loopBranch && !selection && op == ZYDIS_MNEMONIC_CMP && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    const auto constant = std::uint32_t(src.imm.value.u) & (0xffffffffu >> (32 - bits));
                    if (!constant)
                    {
                        LogicResult(Read(dst, w8), bits);
                        return;
                    }
                    // A direct JZ needs equality alone. Compare the extracted
                    // field with an immediate instead of aligning both inputs.
                    if (!flagsLive && bits < 32 && arm::Utils::is_add_sub_imm(constant))
                    {
                        a.sub(FlagResult, Read(dst, w8), constant);
                        ResultFlags(FlagResult, bits);
                        return;
                    }
                }
                if (op == ZYDIS_MNEMONIC_CMP || (bits == 32 && !(decoded[index].Instruction.attributes & ZYDIS_ATTRIB_HAS_LOCK) &&
                                                 (op == ZYDIS_MNEMONIC_ADD || op == ZYDIS_MNEMONIC_SUB || op == ZYDIS_MNEMONIC_INC || op == ZYDIS_MNEMONIC_DEC || op == ZYDIS_MNEMONIC_NEG)))
                {
                    if (op == ZYDIS_MNEMONIC_CMP && selection)
                        deferredCompare = flagsLive ? std::nullopt : std::optional{ index };
                    WordArithmetic(op, dst, src);
                    return;
                }
                const bool logic = op == ZYDIS_MNEMONIC_AND || op == ZYDIS_MNEMONIC_OR || op == ZYDIS_MNEMONIC_XOR || op == ZYDIS_MNEMONIC_TEST;
                const bool same = !mem && src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value == dst.reg.value;
                if (same && op == ZYDIS_MNEMONIC_XOR)
                {
                    if (bits == 32 && !flagsLive && ClearsForSet(Register(dst.reg.value)))
                    {
                        wholeSet = index + 2;
                        return;
                    }
                    Write(dst, wzr);
                    LogicResult(wzr, 32);
                    return;
                }
                const bool selfTest = same && op == ZYDIS_MNEMONIC_TEST;
                if (selfTest && bits < 32)
                {
                    // The signed extract supplies SF directly. Testing for
                    // zero and computing low-byte parity give the same result.
                    if (!fieldTest || fieldTest != index)
                        a.sbfx(FlagResult, Register(dst.reg.value), ShiftOf(dst.reg.value), bits);
                    ClearLogicFlags(FlagResult);
                    ResultFlags(FlagResult, 32);
                    return;
                }
                const bool immediateLogic = logic && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
                std::uint32_t logicalMask = immediateLogic ? std::uint32_t(src.imm.value.u) & (0xffffffffu >> (32 - bits)) : 0;
                if (op == ZYDIS_MNEMONIC_AND && !mem && bits == 32 && immediateLogic && MaskField(Register(dst.reg.value), logicalMask))
                    return;
                if (bitBranch)
                {
                    comparison = mem ? Read(dst, w8) : Register(dst.reg.value);
                    comparisonWidth = bits;
                    testedBit = std::countr_zero(logicalMask) + (mem ? 0 : ShiftOf(dst.reg.value));
                    bitResult = logicalMask == (1u << (bits - 1)) ? 0u - logicalMask : logicalMask;
                    return;
                }
                if (floatAH)
                {
                    // LAHF left a zero-extended byte in Auxiliary with bit
                    // four clear and a byte in CV. AF, CF and OF are zero.
                    // Replicate 0x44 to encode the mask as a logical immediate.
                    a.and_(FlagResult, Auxiliary, 0x44444444);
                    ResultFlags(FlagResult, 32);
                    return;
                }
                if (testStatus)
                {
                    // C0 and C2 are zero or one, so the AF, CF and OF bits
                    // are already clear. FNSTSW AX preserves C3 in W10.
                    if (logicalMask == 1)
                        a.mov(FlagResult, Auxiliary);
                    else if (logicalMask == 0x05)
                        a.orr(FlagResult, Auxiliary, CV, lsl(2));
                    else if (logicalMask == 0x41)
                        a.orr(FlagResult, Auxiliary, w10, lsl(6));
                    else
                    {
                        a.lsl(FlagResult, CV, 2);
                        a.orr(FlagResult, FlagResult, w10, lsl(6));
                    }
                    ResultFlags(FlagResult, 32);
                    return;
                }
                if (op == ZYDIS_MNEMONIC_TEST && bits < 32 && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    const unsigned shift = mem ? 0 : ShiftOf(dst.reg.value);
                    const auto value = mem ? Read(dst, w8) : Register(dst.reg.value);
                    if (!shift && logicalMask && arm::Utils::is_logical_imm(logicalMask, 32))
                        a.and_(FlagResult, value, logicalMask);
                    else
                    {
                        a.mov(w9, logicalMask);
                        a.and_(FlagResult, w9, value, lsr(shift));
                    }
                    ClearLogicFlags(FlagResult);
                    ResultFlags(FlagResult, logicalMask & (1u << (bits - 1)) ? bits : 32);
                    return;
                }
                if (!mem && op == ZYDIS_MNEMONIC_NOT)
                {
                    const auto reg = Register(dst.reg.value);
                    if (bits == 32)
                    {
                        const auto input = copySource ? w(*copySource) : reg;
                        if (!DeferMask(input, ZYDIS_MNEMONIC_AND))
                            a.mvn(reg, input);
                    }
                    else
                        a.eor(reg, reg, ((1u << bits) - 1) << ShiftOf(dst.reg.value));
                    return;
                }
                // Update the containing register directly. Outside the field,
                // AND must preserve bits with ones, OR and XOR with zeros.
                const bool lowPair = !flagsLive && logic && op != ZYDIS_MNEMONIC_TEST && bits < 32 && !mem &&
                                     src.type == ZYDIS_OPERAND_TYPE_REGISTER && !ShiftOf(dst.reg.value) && !ShiftOf(src.reg.value);
                const bool partialMask = !mem && bits < 32 && immediateLogic;
                if (partialMask)
                {
                    const auto shift = ShiftOf(dst.reg.value);
                    logicalMask <<= shift;
                    if (op == ZYDIS_MNEMONIC_AND)
                        logicalMask |= ~(((1u << bits) - 1) << shift);
                }
                const bool mask = logicalMask && arm::Utils::is_logical_imm(logicalMask, 32);
                const bool atomic = mem && (op == ZYDIS_MNEMONIC_XCHG || (decoded[index].Instruction.attributes & ZYDIS_ATTRIB_HAS_LOCK));
                const bool bit = op == ZYDIS_MNEMONIC_BT || op == ZYDIS_MNEMONIC_BTC || op == ZYDIS_MNEMONIC_BTS || op == ZYDIS_MNEMONIC_BTR;
                Gp right = wzr;
                if (op == ZYDIS_MNEMONIC_INC || op == ZYDIS_MNEMONIC_DEC)
                {
                    right = Written;
                }
                else if (lowPair)
                    right = Register(src.reg.value);
                else if (partialMask && !mask)
                {
                    a.mov(w9, logicalMask);
                    right = w9;
                }
                else if (!selfTest && !mask && op != ZYDIS_MNEMONIC_NEG && op != ZYDIS_MNEMONIC_NOT)
                {
                    right = Read(src, w9);
                    if (src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && bits < 32 && !right.is_zr())
                    {
                        a.ubfx(w9, w9, 0, bits);
                    }
                }
                const Label retry = a.new_label();
                Gp left = w8;
                Mem address;
                if (mem)
                {
                    // Exclusives and variable bit positions need the full
                    // address in X13. Other updates can reuse a direct operand.
                    address = atomic || bit ? Memory(dst) : Access(dst, true);
                    if (bit && src.type == ZYDIS_OPERAND_TYPE_REGISTER)
                    {
                        a.asr(w14, right, std::countr_zero(bits));
                        a.add(w13, w13, w14, lsl(std::countr_zero(bits / 8)));
                        if (based)
                        {
                            a.add(x13, Base, x13);
                        }
                    }
                    if (atomic)
                    {
                        // Retry with the incoming carry even if the previous
                        // exclusive store lost a race after computing new flags.
                        const bool carry = op == ZYDIS_MNEMONIC_ADC || op == ZYDIS_MNEMONIC_SBB;
                        if (carry)
                        {
                            a.mov(w16, CV);
                        }
                        a.bind(retry);
                        if (carry)
                        {
                            a.mov(CV, w16);
                        }
                        if (bits == 8)
                        {
                            a.ldaxrb(w8, ptr(x13));
                        }
                        else if (bits == 16)
                        {
                            a.ldaxrh(w8, ptr(x13));
                        }
                        else
                        {
                            a.ldaxr(w8, ptr(x13));
                        }
                    }
                    else
                    {
                        Load(w8, address, bits);
                    }
                }
                // INC and DEC preserve carry. High bits of a low-byte or
                // low-word input cannot affect the result or its sign bit.
                else if (partialMask || lowPair || ((op == ZYDIS_MNEMONIC_INC || op == ZYDIS_MNEMONIC_DEC) && !ShiftOf(dst.reg.value)))
                    left = Register(dst.reg.value);
                else
                {
                    left = copySource ? w(*copySource) : Read(dst, w8);
                    if (op == ZYDIS_MNEMONIC_XADD || op == ZYDIS_MNEMONIC_XCHG || op == ZYDIS_MNEMONIC_CMPXCHG)
                    {
                        a.mov(w8, left);
                        left = w8;
                    }
                }
                switch (op)
                {
                case ZYDIS_MNEMONIC_XCHG:
                    a.mov(w10, right);
                    break;
                case ZYDIS_MNEMONIC_CMPXCHG:
                    a.ubfx(w15, w0, 0, bits);
                    Arithmetic(w15, left, bits, true);
                    a.cmp(w15, left);
                    a.csel(w10, right, left, CondCode::kEQ);
                    break;
                case ZYDIS_MNEMONIC_NOT:
                    a.mvn(w10, left);
                    break;
                case ZYDIS_MNEMONIC_NEG:
                    Arithmetic(wzr, left, bits, true);
                    break;
                case ZYDIS_MNEMONIC_AND:
                case ZYDIS_MNEMONIC_TEST:
                case ZYDIS_MNEMONIC_OR:
                case ZYDIS_MNEMONIC_XOR: {
                    const bool test = op == ZYDIS_MNEMONIC_TEST;
                    const bool direct = partialMask || (!mem && bits == 32);
                    const Gp result = test ? (selfTest ? left : FlagResult) : (direct ? Register(dst.reg.value) : w10);
                    const auto emit = [&](auto operand, auto... shift)
                    {
                        if (op == ZYDIS_MNEMONIC_OR)
                            a.orr(result, left, operand, shift...);
                        else if (op == ZYDIS_MNEMONIC_XOR)
                            a.eor(result, left, operand, shift...);
                        else
                            a.and_(result, left, operand, shift...);
                    };
                    if (shiftedAt && shiftedAt == index)
                    {
                        left = right;
                        emit(shiftedInput, shiftedBy);
                    }
                    else if (mask)
                        emit(logicalMask);
                    else if (!selfTest)
                        emit(right);
                    if (partialMask)
                    {
                        if (flagsLive & (ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_AF))
                            a.sbfx(FlagResult, result, ShiftOf(dst.reg.value), bits);
                        ClearLogicFlags(FlagResult);
                        return;
                    }
                    LogicResult(result, bits);
                    if (test || result.id() != w10.id())
                        return;
                    break;
                }
                case ZYDIS_MNEMONIC_BT:
                case ZYDIS_MNEMONIC_BTR:
                case ZYDIS_MNEMONIC_BTS:
                case ZYDIS_MNEMONIC_BTC:
                    a.and_(w11, right, bits - 1);
                    a.lsr(w12, left, w11);
                    a.bfi(CV, w12, CarryBit, 1);
                    a.lsl(w11, Written, w11);
                    if (op == ZYDIS_MNEMONIC_BTS)
                    {
                        a.orr(w10, left, w11);
                    }
                    else if (op == ZYDIS_MNEMONIC_BTR)
                    {
                        a.bic(w10, left, w11);
                    }
                    else
                    {
                        a.eor(w10, left, w11);
                    }
                    break;
                default:
                    Arithmetic(left, right, bits, op == ZYDIS_MNEMONIC_SUB || op == ZYDIS_MNEMONIC_CMP || op == ZYDIS_MNEMONIC_DEC || op == ZYDIS_MNEMONIC_SBB, op == ZYDIS_MNEMONIC_ADC || op == ZYDIS_MNEMONIC_SBB, op == ZYDIS_MNEMONIC_DEC || op == ZYDIS_MNEMONIC_INC);
                }
                if (op == ZYDIS_MNEMONIC_CMP || op == ZYDIS_MNEMONIC_BT)
                {
                    return;
                }
                if (atomic)
                {
                    if (bits == 8)
                    {
                        a.stlxrb(w14, w10, ptr(x13));
                    }
                    else if (bits == 16)
                    {
                        a.stlxrh(w14, w10, ptr(x13));
                    }
                    else
                    {
                        a.stlxr(w14, w10, ptr(x13));
                    }
                    a.cbnz(w14, retry);
                    a.dmb(11);
                }
                else if (mem)
                {
                    Store(w10, address, bits);
                }
                if (mem)
                {
                    Mark(dst, address);
                }
                if (op == ZYDIS_MNEMONIC_XADD || op == ZYDIS_MNEMONIC_XCHG)
                {
                    Write(src, left);
                }
                if (op == ZYDIS_MNEMONIC_CMPXCHG)
                {
                    a.bfi(w0, left, 0, bits);
                }
                if (!mem)
                {
                    Write(dst, w10);
                }
            }

            /// A constant count needs neither a runtime zero check nor a variable
            /// shift to find the carry bit. Read bits lost by the shift before writing.
            /// @param op Shift or rotate without carry.
            /// @param value Guest word modified in place.
            /// @param count Effective count, already reduced modulo 32.
            void ShiftWord(ZydisMnemonic op, Gp value, unsigned count)
            {
                if (!count)
                    return;
                const bool rotate = op == ZYDIS_MNEMONIC_ROL || op == ZYDIS_MNEMONIC_ROR;
                const bool left = op == ZYDIS_MNEMONIC_SHL || op == ZYDIS_MNEMONIC_ROL;
                const auto input = copySource ? w(*copySource) : value;
                if (shiftedAt && shiftedAt == index)
                {
                    if (left)
                    {
                        // The field stays below the sign bit. No bit shifts
                        // into carry or overflow and AND already cleared AF.
                        const auto mask = std::uint32_t(decoded[index - 1].Operands[1].imm.value.u);
                        a.ubfiz(value, shiftedInput, count, std::countr_one(mask));
                        LogicResult(value, 32);
                        return;
                    }
                    // SHL followed by SAR of the same count extends the low
                    // field. SAR shifts out a zero introduced by SHL.
                    a.sbfx(value, shiftedInput, 0, 32 - count);
                    if (flagsLive & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF))
                        a.mov(CV, wzr);
                    ShiftFlags(value, 32);
                    return;
                }
                if (!rotate && (left || !flagsLive) && block.T2 && !block.Debug && index + 1 < decoded.size() &&
                    !decoded[index].IsBarrier() && !decoded[index].Ruled)
                {
                    const auto& next = decoded[index + 1];
                    const auto operation = next.Instruction.mnemonic;
                    const auto& lhs = next.Operands[0];
                    const auto& rhs = next.Operands[1];
                    const bool same = !next.IsBarrier() && !next.Ruled && lhs.type == ZYDIS_OPERAND_TYPE_REGISTER && lhs.reg.value == decoded[index].Operands[0].reg.value;
                    if (same && left && operation == ZYDIS_MNEMONIC_SAR && rhs.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (rhs.imm.value.u & 31) == count)
                    {
                        shiftedAt = index + 1;
                        shiftedInput = input;
                        return;
                    }
                    if (same && !left && operation == ZYDIS_MNEMONIC_AND && rhs.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                    {
                        const auto mask = std::uint32_t(rhs.imm.value.u);
                        // SAR and SHR agree on bits below the sign fill.
                        if (mask && std::has_single_bit(mask + 1) && count + std::countr_one(mask) <= 32)
                        {
                            shiftedAt = index + 1;
                            shiftedInput = input;
                            return;
                        }
                    }
                    // Exchange the operands of a commutative operation so its
                    // shifted input uses the native barrel shifter. The other
                    // input must still denote the original, unshifted register.
                    if (same && !flagsLive && rhs.type == ZYDIS_OPERAND_TYPE_REGISTER && rhs.reg.value != lhs.reg.value &&
                        (operation == ZYDIS_MNEMONIC_ADD || operation == ZYDIS_MNEMONIC_OR || operation == ZYDIS_MNEMONIC_XOR || operation == ZYDIS_MNEMONIC_AND))
                    {
                        shiftedAt = index + 1;
                        shiftedInput = input;
                        shiftedBy = left ? lsl(count) : op == ZYDIS_MNEMONIC_SAR ? asr(count)
                                                                                 : lsr(count);
                        return;
                    }
                }
                const bool overflow = flagsLive & ZYDIS_CPUFLAG_OF;
                // SHL and ROL take carry from the last discarded bit,
                // ROR from the new sign. With carry in bit 31, XOR puts
                // overflow in bit 30 without disturbing carry.
                const auto capture = [&](Gp top)
                {
                    a.eor(CV, top, top, lsr(1));
                    a.lsr(CV, CV, 31 - CarryBit);
                };
                if (overflow && left)
                {
                    if (count > 1)
                        a.lsl(CV, input, count - 1);
                    capture(count > 1 ? CV : input);
                }
                else if (overflow && op == ZYDIS_MNEMONIC_SHR && count == 1)
                {
                    // Bit zero and the original sign straddle the wrap.
                    a.ror(CV, input, 32 - CarryBit);
                }
                else if (!rotate || !overflow)
                {
                    if (flagsLive & ZYDIS_CPUFLAG_CF)
                    {
                        const unsigned bit = left ? 32 - count : count - 1;
                        a.ror(CV, input, (32 + bit - CarryBit) & 31);
                    }
                    if (overflow)
                    {
                        if (op == ZYDIS_MNEMONIC_SAR)
                            a.bfc(CV, OverflowBit, 1);
                        else
                        {
                            a.lsr(w12, input, 31);
                            a.bfi(CV, w12, OverflowBit, 1);
                        }
                    }
                }
                if (rotate)
                    a.ror(value, input, left ? 32 - count : count);
                else if (left)
                    a.lsl(value, input, count);
                else if (op == ZYDIS_MNEMONIC_SAR)
                    a.asr(value, input, count);
                else
                    a.lsr(value, input, count);
                if (overflow && op == ZYDIS_MNEMONIC_ROR)
                    capture(value);
                if (!rotate)
                    ShiftFlags(value, 32);
            }

            /// @param op Logical or arithmetic shift with no live output flags.
            /// @param dst Byte or word inside a guest register.
            /// @param count Immediate or CL, masked to five bits on both hosts.
            void ShiftField(ZydisMnemonic op, const ZydisDecodedOperand& dst, const ZydisDecodedOperand& count)
            {
                const auto reg = Register(dst.reg.value);
                const auto offset = ShiftOf(dst.reg.value);
                const unsigned bits = dst.size;
                const bool sign = op == ZYDIS_MNEMONIC_SAR;
                const bool left = op == ZYDIS_MNEMONIC_SHL;
                if (count.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    const unsigned n = count.imm.value.u & 31;
                    if (!n)
                        return;
                    if (!sign && n >= bits)
                    {
                        Write(dst, wzr);
                        return;
                    }
                    // A right shift is just a narrower extract. Beyond the
                    // sign bit SAR replicates that bit throughout the field.
                    if (sign)
                    {
                        const auto skip = std::min(n, bits - 1);
                        a.sbfx(w10, reg, offset + skip, bits - skip);
                    }
                    else if (!left)
                        a.ubfx(w10, reg, offset + n, bits - n);
                    else if (!offset)
                        a.lsl(w10, reg, n);
                    else
                    {
                        a.lsr(w10, reg, offset);
                        a.lsl(w10, w10, n);
                    }
                }
                else
                {
                    if (sign)
                        a.sbfx(w10, reg, offset, bits);
                    else if (!left || offset)
                        a.ubfx(w10, reg, offset, bits);
                    if (left)
                        a.lsl(w10, offset ? w10 : reg, w1);
                    else if (sign)
                        a.asr(w10, w10, w1);
                    else
                        a.lsr(w10, w10, w1);
                }
                Write(dst, w10);
            }

            /// @param op Shift or rotate.
            /// @param args Decoded operands.
            void Shift(ZydisMnemonic op, const ZydisDecodedOperand* args)
            {
                const unsigned bits = args[0].size;
                const bool pair = op == ZYDIS_MNEMONIC_SHLD || op == ZYDIS_MNEMONIC_SHRD;
                const bool rotate = op == ZYDIS_MNEMONIC_ROL || op == ZYDIS_MNEMONIC_ROR || op == ZYDIS_MNEMONIC_RCL || op == ZYDIS_MNEMONIC_RCR;
                const bool through = op == ZYDIS_MNEMONIC_RCL || op == ZYDIS_MNEMONIC_RCR;
                const bool left = op == ZYDIS_MNEMONIC_SHL || op == ZYDIS_MNEMONIC_SHLD || op == ZYDIS_MNEMONIC_ROL || op == ZYDIS_MNEMONIC_RCL;
                if (!pair && !rotate && !flagsLive && bits < 32 && args[0].type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    ShiftField(op, args[0], args[1]);
                    return;
                }
                if (!pair && !through && bits == 32 && args[0].type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    const auto reg = Register(args[0].reg.value);
                    if (args[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                    {
                        ShiftWord(op, reg, args[1].imm.value.u & 31);
                        return;
                    }
                    // Both ISAs mask a register count to five bits. A zero
                    // count already preserves the destination and all flags.
                    if (!flagsLive)
                    {
                        const auto input = copySource ? w(*copySource) : reg;
                        if (rotate)
                        {
                            if (left)
                                a.neg(w9, w1);
                            a.ror(reg, input, left ? w9 : w1);
                        }
                        else if (left)
                            a.lsl(reg, input, w1);
                        else if (op == ZYDIS_MNEMONIC_SAR)
                            a.asr(reg, input, w1);
                        else
                            a.lsr(reg, input, w1);
                        return;
                    }
                    if (op == ZYDIS_MNEMONIC_SHL)
                    {
                        // Bit 32 of the wide shift is the guest carry. Skip
                        // all flag writes for a zero count, including CL=32.
                        const auto done = a.new_label();
                        a.and_(w9, w1, 31);
                        a.cbz(w9, done);
                        a.lsl(x10, reg.x(), x9);
                        if (flagsLive & ZYDIS_CPUFLAG_CF)
                            a.lsr(CV.x(), x10, 32 - CarryBit);
                        if (flagsLive & ZYDIS_CPUFLAG_OF)
                        {
                            a.eor(x11, x10, x10, lsr(1));
                            a.lsr(w11, w11, 31);
                            a.bfi(CV, w11, OverflowBit, 1);
                        }
                        a.mov(reg, w10);
                        ShiftFlags(reg, 32);
                        a.bind(done);
                        return;
                    }
                }
                const Gp value = Read(args[0], w8);
                const Label done = a.new_label();
                a.and_(w9, Read(args[pair ? 2 : 1], w9), 31);
                if (through && bits < 32)
                {
                    a.mov(w11, bits + 1);
                    a.udiv(w12, w9, w11);
                    a.msub(w9, w12, w11, w9);
                }
                a.cbz(w9, done);
                if (rotate)
                {
                    const unsigned width = bits + through;
                    if (!through && bits < 32)
                    {
                        a.and_(w9, w9, bits - 1);
                    }
                    a.mov(w11, width);
                    a.sub(w11, w11, w9);
                    a.mov(w10, value);
                    if (through)
                    {
                        a.lsr(w12, CV, CarryBit);
                        a.bfi(x10, x12, bits, 1);
                    }
                    a.lsl(x12, x10, left ? x9 : x11);
                    a.lsr(x10, x10, left ? x11 : x9);
                    a.orr(x10, x10, x12);
                    a.lsr(x11, x10, through ? bits : (left ? 0 : bits - 1));
                }
                else
                {
                    a.mov(w11, bits);
                    a.sub(w11, w11, w9);
                    if (left)
                    {
                        a.lsl(x10, value.x(), x9);
                        a.lsr(x12, x10, bits);
                    }
                    else
                    {
                        a.sub(w12, w9, 1);
                        a.lsr(w12, value, w12);
                        if (op == ZYDIS_MNEMONIC_SAR)
                        {
                            a.sbfx(w10, value, 0, bits);
                            a.asr(w10, w10, w9);
                        }
                        else
                        {
                            a.lsr(w10, value, w9);
                        }
                    }
                    if (pair)
                    {
                        const Gp second = Read(args[1], w15);
                        if (left)
                        {
                            a.lsr(w11, second, w11);
                        }
                        else
                        {
                            a.lsl(w11, second, w11);
                        }
                        a.orr(w10, w10, w11);
                    }
                    a.mov(w11, w12);
                }
                a.bfi(CV, w11, CarryBit, 1);
                a.lsr(w12, w10, bits - 1);
                if (left)
                {
                    a.eor(w12, w12, w11);
                }
                else if (rotate)
                {
                    a.eor(w12, w12, w10, lsr(bits - 2));
                }
                else
                {
                    a.eor(w12, w12, value, lsr(bits - 1));
                }
                a.bfi(CV, w12, OverflowBit, 1);
                if (bits < 32)
                {
                    a.ubfx(w10, w10, 0, bits);
                }
                if (!rotate)
                {
                    ShiftFlags(w10, bits);
                }
                Write(args[0], w10);
                a.bind(done);
            }

            /// @param sign Signed or unsigned division.
            /// @return Whether CDQ or XOR EDX,EDX just extended EAX.
            bool ExtendedDividend(bool sign) const
            {
                if (!index || !block.T2 || block.Debug || decoded[index].Ruled || decoded[index].IsBarrier())
                    return false;
                const auto& prev = decoded[index - 1];
                if (prev.Ruled || prev.IsBarrier())
                    return false;
                if (sign)
                    return prev.Instruction.mnemonic == ZYDIS_MNEMONIC_CDQ;
                const auto edx = [](const auto& op)
                {
                    return op.type == ZYDIS_OPERAND_TYPE_REGISTER && op.reg.value == ZYDIS_REGISTER_EDX;
                };
                return prev.Instruction.mnemonic == ZYDIS_MNEMONIC_XOR && edx(prev.Operands[0]) && edx(prev.Operands[1]);
            }

            /// @param bits Width of the byte or word result in W10.
            /// @param sign Compare against sign or zero extension to detect overflow.
            void CheckNarrow(unsigned bits, bool sign)
            {
                if (sign)
                    a.cmp(w10, w10, bits == 8 ? sxtb(0) : sxth(0));
                else
                    a.cmp(w10, w10, bits == 8 ? uxtb(0) : uxth(0));
            }

            /// @param divisor Original register or zero-extended operand.
            /// @param bits Width of the quotient and remainder.
            /// @param sign Whether this is IDIV.
            void Divide(Gp divisor, unsigned bits, bool sign)
            {
                Flush();
                const auto fault = a.new_label();
                divideFaults.push_back({ fault, decoded[index].Address });
                if (bits == 32)
                {
                    // EAX and EDX must retain their guest values on a fault.
                    if (ExtendedDividend(sign))
                    {
                        a.cbz(divisor, fault);
                        if (sign)
                        {
                            // Only INT_MIN / -1 can overflow after CDQ.
                            a.negs(w8, w0);
                            a.ccmn(divisor, 1, 0, CondCode::kVS);
                            a.b_eq(fault);
                            a.sdiv(w10, w0, divisor);
                        }
                        else
                            a.udiv(w10, w0, divisor);
                    }
                    else
                    {
                        a.orr(x8, x0, x2, lsl(32));
                        if (sign)
                        {
                            a.cbz(divisor, fault);
                            a.sxtw(x9, divisor);
                            a.sdiv(x10, x8, x9);
                            a.cmp(x10, w10, sxtw(0));
                            a.b_ne(fault);
                        }
                        else
                        {
                            // The quotient fits exactly when EDX is below the
                            // divisor. This also rejects division by zero.
                            a.cmp(w2, divisor);
                            a.b_hs(fault);
                            a.udiv(x10, x8, divisor.x());
                        }
                    }
                    // The remainder fits in one word, even for signed division.
                    a.msub(w2, w10, divisor, w0);
                    a.mov(w0, w10);
                    return;
                }

                a.cbz(divisor, fault);
                if (bits == 8 && sign)
                    a.sxth(w8, w0);
                else
                    a.uxth(w8, w0);
                if (bits == 16)
                    a.bfi(w8, w2, 16, 16);
                if (sign)
                {
                    a.sbfx(w9, divisor, 0, bits);
                    a.sdiv(w10, w8, w9);
                }
                else
                    a.udiv(w10, w8, divisor);
                CheckNarrow(bits, sign);
                a.b_ne(fault);
                a.msub(w11, w10, divisor, w8);
                a.bfi(w0, w10, 0, bits);
                a.bfi(bits == 8 ? w0 : w2, w11, bits == 8 ? 8 : 0, bits);
            }

            /// @param op Signed or unsigned multiplication or division.
            /// @param args Decoded operands.
            void Product(ZydisMnemonic op, const ZydisDecodedOperand* args)
            {
                const unsigned bits = args[0].size;
                const bool sign = op == ZYDIS_MNEMONIC_IMUL || op == ZYDIS_MNEMONIC_IDIV;
                const unsigned count = decoded[index].Instruction.operand_count_visible;
                const Gp first = copySource ? w(*copySource) : (count == 1 ? w0 : Read(args[count - 2], w8));
                const Gp second = Read(args[count - 1], w9);
                if (op == ZYDIS_MNEMONIC_DIV || op == ZYDIS_MNEMONIC_IDIV)
                {
                    Divide(second, bits, sign);
                    return;
                }
                const bool flags = flagsLive & (ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_OF);
                if (bits == 32)
                {
                    if (!flags && count > 1)
                    {
                        const auto result = Register(args[0].reg.value);
                        if (multiplyAdd)
                            a.madd(result, first, second, Read(decoded[index + 1].Operands[1], w11));
                        else
                            a.mul(result, first, second);
                        return;
                    }
                    if (sign)
                        a.smull(x10, first, second);
                    else
                        a.umull(x10, first, second);
                    if (flags)
                        a.cmp(x10, w10, sign ? sxtw(0) : uxtw(0));
                }
                else
                {
                    // The full product of two narrow operands fits in W10.
                    if (sign)
                    {
                        a.sbfx(w8, first, 0, bits);
                        a.sbfx(w9, second, 0, bits);
                    }
                    else
                    {
                        a.ubfx(w8, first, 0, bits);
                        a.ubfx(w9, second, 0, bits);
                    }
                    a.mul(w10, w8, w9);
                    if (flags)
                        CheckNarrow(bits, sign);
                }
                if (flags)
                    a.csetm(CV, CondCode::kNE);
                if (count != 1)
                    Write(args[0], w10);
                else if (bits == 32)
                {
                    a.lsr(x2, x10, 32);
                    a.mov(w0, w10);
                }
                else
                {
                    a.bfi(w0, w10, 0, 16);
                    if (bits == 16)
                    {
                        a.lsr(w11, w10, 16);
                        a.bfi(w2, w11, 0, 16);
                    }
                }
            }

            /// Loads a page-bounded vector into Q28 and its zero mask into X9.
            /// @param pointer Guest address of the first byte.
            void ScanMask(Gp pointer)
            {
                a.ldr(q28, ptr(Base, pointer.x()));
                a.cmeq(v29.b16(), v28.b16(), 0);
                // Each matching byte contributes four adjacent bits. The
                // first set bit identifies the first terminator.
                a.shrn(v29.b8(), v29.h8(), 4);
                a.fmov(x9, d29);
            }

            /// Read up to sixteen bytes of a zero-terminated scan. Leave the
            /// last byte and its address for the original INC, TEST and linked
            /// back edge, including their normal exit and invalidation paths.
            /// @param pointer Guest pointer to the byte under test.
            /// @return First zero or the last nonzero byte in W8.
            Gp ScanByte(Gp pointer)
            {
                constexpr unsigned pageMask = (1u << guest::WriteMarks::PageShift) - 1;
                const auto scalar = a.new_label();
                const auto found = a.new_label();
                const auto done = a.new_label();
                a.and_(w9, pointer, pageMask);
                a.cmp(w9, pageMask - 15);
                a.b_hi(scalar);
                ScanMask(pointer);
                a.cbnz(x9, found);
                a.umov(w8, v28.b(15));
                a.add(pointer, pointer, 15);
                a.b(done);
                a.bind(scalar);
                a.ldrb(w8, ptr(Base, pointer.x()));
                a.b(done);
                a.bind(found);
                a.rbit(x9, x9);
                a.clz(x9, x9);
                a.add(pointer, pointer, w9, lsr(2));
                a.mov(w8, wzr);
                a.bind(done);
                return w8;
            }

            /// Read a candidate vector for a byte copy. The destination in
            /// W13 and the number of nonzero bytes in W9 survive to the adjacent store.
            /// @param pointer Guest address of the source.
            /// @param delta Distance between source and destination.
            /// @return First byte in W8, observable if the store faults.
            Gp LoadScanCopy(Gp pointer, Gp delta)
            {
                constexpr unsigned pageMask = (1u << guest::WriteMarks::PageShift) - 1;
                const auto scalar = a.new_label();
                const auto done = a.new_label();
                a.add(w13, pointer, delta);
                a.orr(w9, pointer, w13);
                a.and_(w9, w9, pageMask);
                a.cmp(w9, pageMask - 15);
                a.b_hi(scalar);
                // Also cover aliasing through mirrored reservations.
                a.and_(w9, delta, pageMask);
                a.cmp(w9, 16);
                a.b_lo(scalar);
                ScanMask(pointer);
                a.rbit(x9, x9);
                a.clz(x9, x9);
                a.lsr(w9, w9, 2);
                a.umov(w8, v28.b(0));
                a.b(done);
                a.bind(scalar);
                a.ldrb(w8, ptr(Base, pointer.x()));
                a.mov(w9, wzr);
                a.bind(done);
                return w8;
            }

            /// @param dst Destination at the current pointer plus a constant register.
            /// @param src Guest byte holding the first character.
            void StoreScanCopy(const ZydisDecodedOperand& dst, const ZydisDecodedOperand& src)
            {
                const auto scalar = a.new_label();
                const auto done = a.new_label();
                const auto pointer = Register(dst.mem.index);
                const auto tail = a.new_label();
                a.cbz(w9, scalar);
                a.cmp(w9, 15);
                a.b_lo(tail);
                a.str(q28, ptr(Base, x13));
                a.umov(w8, v28.b(15));
                Write(src, w8);
                a.add(pointer, pointer, 15);
                a.b(done);
                a.bind(tail);
                // A terminator in lanes 1..14. Store exactly the prefix and
                // its terminator, all in one page. Update the guest state
                // after the stores so a fault still sees the first byte.
                a.add(x10, Base, x13);
                a.add(w11, w9, 1);
                const auto part = [&](Vec value, unsigned bit)
                {
                    const auto skip = a.new_label();
                    a.tbz(w11, bit, skip);
                    a.str(value, ptr_post(x10, 1u << bit));
                    if (bit)
                        a.ext(v28.b16(), v28.b16(), v28.b16(), 1u << bit);
                    a.bind(skip);
                };
                part(d28, 3);
                part(s28, 2);
                part(h28, 1);
                part(b28, 0);
                Write(src, wzr);
                a.add(pointer, pointer, w9);
                a.b(done);
                a.bind(scalar);
                a.strb(w8, ptr(Base, x13));
                a.bind(done);
                const auto start = Position();
                MarkPage(w13);
                Span(start, CodePart::WriteMarks);
            }

            /// @return Known byte count, or zero for the general loop.
            unsigned FixedStringBytes() const
            {
                if (decoded[index].IsBarrier() || decoded[index].Ruled)
                    return 0;
                for (unsigned i = index; i && index - i < 5;)
                {
                    const auto& prev = decoded[--i];
                    if (prev.IsBarrier() || prev.Ruled)
                        break;
                    const auto op = prev.Instruction.mnemonic;
                    if (op == ZYDIS_MNEMONIC_PUSH)
                        continue;
                    // The compiler often clears EAX or advances a pointer
                    // after loading ECX. Stop on any write to CL, CH or CX.
                    if (op != ZYDIS_MNEMONIC_MOV && op != ZYDIS_MNEMONIC_LEA && op != ZYDIS_MNEMONIC_XOR &&
                        op != ZYDIS_MNEMONIC_ADD && op != ZYDIS_MNEMONIC_DEC)
                        break;
                    const auto& dst = prev.Operands[0];
                    if (dst.type != ZYDIS_OPERAND_TYPE_REGISTER || Register(dst.reg.value) != w1)
                        continue;
                    const auto& src = prev.Operands[1];
                    if (op == ZYDIS_MNEMONIC_MOV && dst.reg.value == ZYDIS_REGISTER_ECX && src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                        src.imm.value.u >= 4 && src.imm.value.u <= 68)
                        return unsigned(src.imm.value.u) * 4;
                    break;
                }
                return 0;
            }

            /// Transfer a page-local range, then publish one write mark.
            /// @param copy Read ESI for a copy, otherwise Q28 holds the fill pattern.
            /// @param bytes Exact multiple of four.
            void FixedString(bool copy, unsigned bytes)
            {
                if (based)
                {
                    if (copy)
                        a.add(x8, Base, x6);
                    a.add(x9, Base, x7);
                }
                const auto src = based ? x8 : x6;
                const auto dst = based ? x9 : x7;
                unsigned offset = 0;
                // Independent STRs benchmark faster than pairs for fills
                // followed by a scalar read of the filled range.
                const auto part = [&](Vec reg, unsigned size)
                {
                    while (offset + size <= bytes)
                    {
                        if (copy)
                            a.ldr(reg, ptr(src, offset));
                        a.str(reg, ptr(dst, offset));
                        offset += size;
                    }
                };
                part(q28, 16);
                part(d28, 8);
                part(s28, 4);
                const auto start = Position();
                MarkPage(w7);
                Span(start, CodePart::WriteMarks);
                if (copy)
                    a.add(w6, w6, bytes);
                a.add(w7, w7, bytes);
                a.mov(w1, wzr);
            }

            /// Transfer complete vectors of a forward REP MOVS or STOS. Never
            /// speculate across a page boundary or an overlapping source.
            /// @param copy Read ESI for MOVS, otherwise broadcast EAX.
            /// @param bits Width of one guest element.
            /// @param done Continuation when no scalar tail remains.
            /// @param fixed Byte count of a known short transfer, or zero for a loop.
            void VectorString(bool copy, unsigned bits, Label done, unsigned fixed)
            {
                constexpr unsigned pageMask = (1u << guest::WriteMarks::PageShift) - 1;
                const auto loop = a.new_label();
                const auto scalar = a.new_label();
                const unsigned batch = 128 / bits;
                a.tbnz(Flags, 10, scalar);
                if (!fixed)
                {
                    a.cmp(w1, batch);
                    a.b_lo(scalar);
                }
                if (copy)
                {
                    // Check within-page distance so mirrored pages also work.
                    // Each store precedes the next load, so only forward
                    // overlap within a single vector needs scalar ordering.
                    a.sub(w12, w7, w6);
                    a.sub(w12, w12, 1);
                    a.and_(w12, w12, pageMask);
                    a.cmp(w12, 15);
                    a.b_lo(scalar);
                }
                else
                    a.dup(bits == 8 ? v28.b16() : (bits == 16 ? v28.h8() : v28.s4()), w0);
                const auto checkPage = [&](unsigned span, Label fallback)
                {
                    if (copy)
                        a.orr(w12, w6, w7);
                    a.and_(w12, copy ? w12 : w7, pageMask);
                    a.cmp(w12, pageMask - (span - 1));
                    a.b_hi(fallback);
                };
                if (fixed)
                {
                    // A long range can cross a page even when each vector
                    // fits. Keep the checked vector loop for that case.
                    checkPage(fixed, fixed > 64 ? loop : scalar);
                    FixedString(copy, fixed);
                    a.b(done);
                    if (fixed <= 64)
                    {
                        a.bind(scalar);
                        return;
                    }
                }
                a.bind(loop);
                checkPage(16, scalar);
                if (copy)
                    a.ldr(q28, ptr(Base, x6));
                a.str(q28, ptr(Base, x7));
                const auto start = Position();
                // Streaming copies benefit from overlapping iterations.
                // Use a release store here to avoid a full barrier per vector.
                a.add(x14, Pages, x7, lsr(guest::WriteMarks::PageShift));
                // The typed AsmJit stlrb overload selects STLLRB (Armv8.1).
                a.emit(Inst::kIdStlrb, Written, ptr(x14));
                Span(start, CodePart::WriteMarks);
                if (copy)
                    a.add(w6, w6, 16);
                a.add(w7, w7, 16);
                a.sub(w1, w1, batch);
                a.cmp(w1, batch);
                a.b_hs(loop);
                a.cbz(w1, done);
                a.bind(scalar);
            }

            /// @param ins String operation including any repeat prefix.
            void String(const DecodedInstruction& ins)
            {
                const auto& inst = ins.Instruction;
                const auto op = inst.mnemonic;
                const unsigned bits = inst.operand_width;
                const bool rep = inst.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE);
                const bool load = op == ZYDIS_MNEMONIC_LODSB || op == ZYDIS_MNEMONIC_LODSW || op == ZYDIS_MNEMONIC_LODSD;
                const bool copy = op == ZYDIS_MNEMONIC_MOVSB || op == ZYDIS_MNEMONIC_MOVSW || op == ZYDIS_MNEMONIC_MOVSD;
                const bool store = op == ZYDIS_MNEMONIC_STOSB || op == ZYDIS_MNEMONIC_STOSW || op == ZYDIS_MNEMONIC_STOSD;
                const bool compare = op == ZYDIS_MNEMONIC_CMPSB || op == ZYDIS_MNEMONIC_CMPSW || op == ZYDIS_MNEMONIC_CMPSD;
                const bool scan = op == ZYDIS_MNEMONIC_SCASB || op == ZYDIS_MNEMONIC_SCASW || op == ZYDIS_MNEMONIC_SCASD;
                const Label loop = a.new_label();
                const Label done = a.new_label();
                if (rep)
                {
                    const bool vector = block.T2 && !block.Debug && inst.address_width == 32 && (copy || store);
                    const auto fixed = vector && bits == 32 ? FixedStringBytes() : 0;
                    if (!fixed)
                        a.cbz(w1, done);
                    if (vector)
                        VectorString(copy, bits, done, fixed);
                }
                a.tst(Flags, 0x400);
                a.mov(w15, bits / 8);
                a.cneg(w15, w15, CondCode::kNE);
                if (scan || store)
                    a.ubfx(w8, w0, 0, bits);
                a.bind(loop);
                if (load || copy || compare)
                    Load(w8, ptr(Base, x6), bits);
                if (load)
                    a.bfi(w0, w8, 0, bits);
                if (store || copy)
                {
                    Store(w8, ptr(Base, x7), bits);
                    Mark(ins.Operands[0], w7);
                }
                if (compare || scan)
                    Load(w9, ptr(Base, x7), bits);
                if (load || copy || compare)
                {
                    a.add(w6, w6, w15);
                }
                if (!load)
                {
                    a.add(w7, w7, w15);
                }
                if (compare || scan)
                {
                    if (rep)
                    {
                        // Only equality controls repetition. When ECX reaches
                        // zero, supply the opposite condition to end the loop.
                        const bool unequal = inst.attributes & ZYDIS_ATTRIB_HAS_REPNE;
                        a.subs(w1, w1, 1);
                        a.ccmp(w8, w9, unequal ? 4 : 0, CondCode::kNE);
                        a.b(unequal ? CondCode::kNE : CondCode::kEQ, loop);
                    }
                    // Only the last pair contributes to the guest flags.
                    // A zero initial count skips this along with the loads.
                    if (flagsLive)
                        Arithmetic(w8, w9, bits, true);
                }
                else if (rep)
                {
                    a.sub(w1, w1, 1);
                    a.cbnz(w1, loop);
                }
                a.bind(done);
            }

            /// Register allocation during translation only. The emitted code has
            /// neither indexed x87 storage nor a runtime stack pointer.
            std::array<Vec, 8> fp = { d8, d9, d10, d11, d12, d13, d14, d15 };
            int depthChange = 0; ///< Deferred TOP bits for observed status words.

            /// @return Register assigned to a new floating result.
            Vec Allocate()
            {
                std::rotate(fp.rbegin(), fp.rbegin() + 1, fp.rend());
                --depthChange;
                return fp.front();
            }

            /// Releases the current result without emitting any code.
            void Release()
            {
                std::rotate(fp.begin(), fp.begin() + 1, fp.end());
                ++depthChange;
            }

            /// Folds the block's change in depth into FNSTSW's visible bits.
            void CommitStatus()
            {
                const unsigned delta = unsigned(depthChange) & 7;
                if (delta == 4)
                    a.eor(Status, Status, 1u << 13);
                else if (delta)
                {
                    // The add leaves bits 0..10 intact. Copy through TOP
                    // only, discarding any carry into C3 and the control word.
                    Offset(w11, Status, (delta == 7 ? -1 : int(delta)) * 0x800);
                    a.bfxil(Status, w11, 0, 14);
                }
                depthChange = 0;
            }

            /// @param value FP64 arithmetic result to round to the selected precision.
            void Precision(Vec value);
            /// @param value Source of FRNDINT or an integer store.
            /// @return The integer-valued double in D29.
            Vec Round(Vec value);
            /// @param operand Source memory or logical FP name.
            /// @param integer Whether the memory operand is signed integer.
            /// @param out Destination for memory operands.
            /// @return The source as a double.
            Vec ReadFP(const ZydisDecodedOperand& operand, bool integer, Vec out = d28);

            bool nextRewrite = false; ///< The next instruction has a stack forwarding action.
            unsigned pairedStore = 0; ///< Index of a store already emitted by the preceding STP.
            /// @return Whether a pair shares a native stack store.
            bool StorePair();
            unsigned scalarStore = 0; ///< Index following an emitted scalar store.
            Vec storedLane;           ///< Register containing the stored bits.
            /// @param load Candidate dword read from the guest stack.
            /// @return Register whose bits the immediately preceding store wrote.
            std::optional<Gp> ForwardInteger(const ZydisDecodedOperand& load) const;
            /// @param load Candidate scalar read from the guest stack.
            /// @return The preceding store's lane when both access the same private slot.
            std::optional<Vec> ForwardScalar(const ZydisDecodedOperand& load) const;
            /// @param src Memory input of MINSS or MAXSS.
            /// @return An unchanged XMM register that supplied the bound.
            std::optional<Vec> StackBound(const ZydisDecodedOperand& src) const;

            /// Loads a double from the block's literal pool.
            /// @param reg Destination scalar register.
            /// @param value Constant to load.
            void Number(Vec reg, double value)
            {
                a.ldr(reg, AddConstant(std::as_bytes(std::span(&value, 1)), 8));
            }

            /// Emits a Horner chain using D31 for each coefficient.
            /// @param result Destination scalar register.
            /// @param input Reduced argument.
            /// @param degree Highest power.
            /// @param coefficient Maps a power to its coefficient at translation time.
            void Polynomial(Vec result, Vec input, int degree, auto coefficient)
            {
                Number(result, coefficient(degree));
                for (int i = degree - 1; i >= 0; --i)
                {
                    Number(d31, coefficient(i));
                    a.fmadd(result, result, input, d31);
                }
            }

            /// @param op Transcendental or scale operation.
            /// @return Whether the operation was handled.
            bool Function(ZydisMnemonic op);
            /// @param op Environment save or restore.
            /// @param memory Guest memory operand.
            void Environment(ZydisMnemonic op, const ZydisDecodedOperand& memory);

            /// Emit the assignment on the fallthrough of a short branch.
            void ConditionalAssignment();

            /// Reconciles the floating register allocation with the inter-block ABI.
            void NormalizeFP();
            /// @return True if this was a supported floating instruction.
            bool Floating();
            /// @return True if this was a supported packed or scalar vector operation.
            bool Vector();

            unsigned scalarAt = 0; ///< Index of the operation receiving lane zero from S29.

            /// @param out Destination whose upper lanes must survive.
            void MergeScalar(Vec out);

            std::bitset<8> scalarXmm;                              ///< XMM registers whose upper 96 bits are known zero.
            std::bitset<Translator::MaxBlockInstructions> rotated; ///< Copied rotation already emitted from its original input.
            std::array<std::uint8_t, 2> tableMask{};               ///< Shuffle order held by each table.
            /// @param mask Lane order.
            /// @return A NEON byte index vector.
            Vec ShuffleTable(std::uint8_t mask);
            /// @param input Register rotated in place.
            /// @param mask First XYZ rotation.
            void RotateCopy(Vec input, std::uint8_t mask);
            std::array<unsigned, 2> tableAfter{};                       ///< SHUFPS table available in Q30 or Q31 after this instruction.
            std::bitset<Translator::MaxBlockInstructions> singleSource; ///< SHUFPS reads a forwarded register copy.

            /// @return Whether a following shuffle can read this move's source directly.
            bool ForwardShuffle();

            unsigned packedEnd = 0; ///< End of a packed maximum already emitted.
            /// @return Whether two copies of one stack value feed a signed MMX maximum.
            bool PackedMaximum() const;
            unsigned broadcast = 0; ///< Index of the shuffle already emitted with MOVSS.
            /// @return Whether the following shuffle broadcasts the loaded lane.
            bool BroadcastsScalar() const;

            /// Permute four dwords from one source.
            /// @param out Destination vector, possibly also the input.
            /// @param in Source vector.
            /// @param mask Four little-endian pairs of lane indices.
            void Shuffle(Vec out, Vec in, std::uint8_t mask);
            /// @param op Packed integer instruction.
            /// @param out Destination NEON register.
            /// @param in Source register.
            /// @param wide True for 128-bit XMM operands.
            /// @return True when lowered.
            bool Packed(ZydisMnemonic op, Vec out, Vec in, bool wide);
            /// @return True when a T2 rewrite supplied the complete instruction.
            bool RewriteStack();
        };

        void BlockBuilder::Translate()
        {
            const auto& ins = decoded[index];
            const auto& inst = ins.Instruction;
            const auto op = inst.mnemonic;
            const auto* args = ins.Operands.data();
            const auto& dst = args[0];
            const auto& src = args[1];
            if (signCorrection && op == ZYDIS_MNEMONIC_FADD)
            {
                // Preserve the original memory access and precision only
                // on the negative path, even if the addend is patched.
                const auto join = a.new_label();
                a.tbz(comparison, 31, join);
                Floating();
                a.bind(join);
                globalAddress.reset();
                return;
            }
            if (guarded)
            {
                ConditionalAssignment();
                return;
            }
            if (extendedSet)
            {
                extendedSet = false;
                return;
            }
            if (op == ZYDIS_MNEMONIC_WBINVD)
            {
                return;
            }
            if (op == ZYDIS_MNEMONIC_RDTSC)
            {
                Flush();
                a.mov(w16, unsigned(execute::ServiceRequest::ReadTimeStampCounter));
                a.str(w16, Field(offsetof(ThreadContext, Service)));
                StoreIP(a, ins.GetNextAddress());
                Transfer(a, exitStub);
                ended = true;
                return;
            }
            if ((inst.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) || inst.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR)
            {
                Stop(guest::StopReason::UnsupportedInstruction, ins.Address);
                return;
            }
            if (rewrite.Kind != StackForwarding::Rewrite::None && RewriteStack())
            {
                return;
            }
            switch (inst.meta.category)
            {
            case ZYDIS_CATEGORY_COND_BR:
                Branch(op, args);
                return;
            case ZYDIS_CATEGORY_CALL:
                Call(dst);
                return;
            case ZYDIS_CATEGORY_RET:
                ReturnFromFunction(inst.operand_count_visible ? dst.imm.value.u : 0);
                return;
            case ZYDIS_CATEGORY_UNCOND_BR:
                if (dst.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                {
                    JumpTo(ins.GetNextAddress() + std::uint32_t(dst.imm.value.s));
                }
                else
                {
                    Flush();
                    const auto start = Position();
                    LoadTarget(dst);
                    LookUp(a);
                    Span(start, CodePart::IndirectLookup);
                    ended = true;
                }
                return;
            case ZYDIS_CATEGORY_CMOV: {
                const auto value = SelectValue(src);
                if (!selection)
                    a.cmp(Condition(inst.opcode), 0);
                const auto result = dst.size == 32 ? Register(dst.reg.value) : w10;
                a.csel(result, value, Register(dst.reg.value), selection.value_or(CondCode::kNE));
                Write(dst, result);
                return;
            }
            case ZYDIS_CATEGORY_SETCC:
                extendedSet = selection && ExtendsSet(dst);
                if (extendedSet || (wholeSet && index == wholeSet))
                {
                    const auto out = Register(dst.reg.value);
                    if (selection)
                        a.cset(out, *selection);
                    else
                        Condition(inst.opcode, out);
                }
                else if (selection)
                {
                    a.cset(w10, *selection);
                    Write(dst, w10);
                }
                else
                    Write(dst, Condition(inst.opcode));
                return;
            case ZYDIS_CATEGORY_STRINGOP:
                String(ins);
                return;
            default:
                break;
            }
            switch (op)
            {
            case ZYDIS_MNEMONIC_NOP:
            case ZYDIS_MNEMONIC_PREFETCHNTA:
            case ZYDIS_MNEMONIC_PREFETCHT0:
            case ZYDIS_MNEMONIC_PREFETCHT1:
            case ZYDIS_MNEMONIC_PREFETCHT2:
            case ZYDIS_MNEMONIC_EMMS:
            case ZYDIS_MNEMONIC_FWAIT:
                return;
            case ZYDIS_MNEMONIC_PAUSE:
                a.yield();
                return;
            case ZYDIS_MNEMONIC_SFENCE:
            case ZYDIS_MNEMONIC_LFENCE:
            case ZYDIS_MNEMONIC_MFENCE:
                a.dmb(11);
                return;
            case ZYDIS_MNEMONIC_MOV:
            case ZYDIS_MNEMONIC_MOVNTI:
            case ZYDIS_MNEMONIC_MOVZX:
                if (copySource)
                    return;
                switch (vectorScan)
                {
                case ByteAction::Scan:
                    Write(dst, ScanByte(Register(src.mem.base)));
                    return;
                case ByteAction::CopyLoad:
                    Write(dst, LoadScanCopy(Register(src.mem.base), Register(decoded[index + 1].Operands[0].mem.base)));
                    return;
                case ByteAction::CopyStore:
                    StoreScanCopy(dst, src);
                    return;
                case ByteAction::None:
                    break;
                }
                // A sign-extending load gives TEST the complete flag result.
                // BFI writes only the original byte or word into the guest GPR.
                if (op == ZYDIS_MNEMONIC_MOV && dst.type == ZYDIS_OPERAND_TYPE_REGISTER && dst.size < 32 &&
                    src.type == ZYDIS_OPERAND_TYPE_MEMORY && block.T2 && !block.Debug && !ins.IsBarrier() && !ins.Ruled &&
                    !flagsLive && index + 1 < decoded.size())
                {
                    const auto& test = decoded[index + 1];
                    if (test.Instruction.mnemonic == ZYDIS_MNEMONIC_TEST && !test.IsBarrier() && !test.Ruled &&
                        test.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && test.Operands[0].reg.value == dst.reg.value &&
                        test.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER && test.Operands[1].reg.value == dst.reg.value)
                    {
                        if (dst.size == 8)
                            a.ldrsb(FlagResult, Access(src));
                        else
                            a.ldrsh(FlagResult, Access(src));
                        Write(dst, FlagResult);
                        fieldTest = index + 1;
                        return;
                    }
                }
                if (dst.type == ZYDIS_OPERAND_TYPE_REGISTER && dst.size == 32)
                {
                    if (src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.size == 32)
                    {
                        if (const auto lane = ForwardScalar(src))
                        {
                            a.fmov(Register(dst.reg.value), *lane);
                            return;
                        }
                    }
                    Write(dst, Read(src, Register(dst.reg.value)));
                    if (dst.reg.value == ZYDIS_REGISTER_EBP && src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value == ZYDIS_REGISTER_ESP)
                        framePointer = true;
                }
                else if (src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && src.imm.value.u == 1)
                    Write(dst, Written);
                else if (op == ZYDIS_MNEMONIC_MOV && src.type == ZYDIS_OPERAND_TYPE_REGISTER && !ShiftOf(src.reg.value))
                {
                    // STRB, STRH and BFI already truncate the source.
                    Write(dst, Register(src.reg.value));
                }
                else
                {
                    Write(dst, Read(src, w8));
                }
                return;
            case ZYDIS_MNEMONIC_MOVSX: {
                const Gp out = dst.size == 32 ? Register(dst.reg.value) : w8;
                if (src.type == ZYDIS_OPERAND_TYPE_REGISTER)
                    a.sbfx(out, Register(src.reg.value), ShiftOf(src.reg.value), src.size);
                else if (src.size == 8)
                    a.ldrsb(out, Access(src));
                else
                    a.ldrsh(out, Access(src));
                Write(dst, out);
                return;
            }
            case ZYDIS_MNEMONIC_LEA:
                if (dst.size == 32)
                {
                    if (inst.address_width == 32 && src.mem.disp.value == -1 && src.mem.base != ZYDIS_REGISTER_NONE &&
                        src.mem.index == ZYDIS_REGISTER_NONE && DeferMask(Register(src.mem.base), ZYDIS_MNEMONIC_NOT))
                        return;
                    if (ReuseOffset(src))
                        a.mov(Register(dst.reg.value), w13);
                    else
                        EffectiveOffset(Register(dst.reg.value), src);
                }
                else
                {
                    EffectiveOffset(w13, src);
                    Write(dst, w13);
                }
                return;
            case ZYDIS_MNEMONIC_XLAT:
                a.uxtb(w8, w0);
                a.add(w8, w8, w3);
                a.ldrb(w8, ptr(Base, x8));
                a.bfi(w0, w8, 0, 8);
                return;
            case ZYDIS_MNEMONIC_CBW:
                a.sxtb(w8, w0);
                a.bfi(w0, w8, 0, 16);
                return;
            case ZYDIS_MNEMONIC_CWDE:
                a.sxth(w0, w0);
                return;
            case ZYDIS_MNEMONIC_CWD:
                a.sbfx(w8, w0, 15, 1);
                a.bfi(w2, w8, 0, 16);
                return;
            case ZYDIS_MNEMONIC_CDQ:
                a.asr(w2, w0, 31);
                return;
            case ZYDIS_MNEMONIC_BSWAP:
                a.rev(Register(dst.reg.value), Register(dst.reg.value));
                return;
            case ZYDIS_MNEMONIC_BSF:
            case ZYDIS_MNEMONIC_BSR: {
                const auto value = Read(src, w8);
                a.cmp(value, 0);
                // BSF/BSR replace only the zero test. Adjust the high
                // word so its XOR with the new low word is unchanged.
                a.eor(x12, FlagResult.x(), FlagResult.x(), lsr(32));
                a.eor(w12, w12, value);
                // The correction only needs the sign and low byte. An
                // input bit at position eight must never suppress AF.
                a.bfc(w12, ClearAF - 32, 1);
                PreserveAuxiliary(value);
                a.orr(FlagResult.x(), value.x(), x12, lsl(32));
                if (op == ZYDIS_MNEMONIC_BSF)
                {
                    a.rbit(w10, value);
                    a.clz(w10, w10);
                }
                else
                {
                    a.clz(w10, value);
                    a.eor(w10, w10, 31);
                }
                a.csel(w10, Register(dst.reg.value), w10, CondCode::kEQ);
                Write(dst, w10);
                return;
            }
            case ZYDIS_MNEMONIC_CLC:
                a.bfc(CV, CarryBit, 1);
                return;
            case ZYDIS_MNEMONIC_STC:
                a.orr(CV, CV, 1u << CarryBit);
                return;
            case ZYDIS_MNEMONIC_CMC:
                a.eor(CV, CV, 1u << CarryBit);
                return;
            case ZYDIS_MNEMONIC_CLD:
                a.bfc(Flags, 10, 1);
                return;
            case ZYDIS_MNEMONIC_STD:
                a.orr(Flags, Flags, 1024);
                return;
            case ZYDIS_MNEMONIC_LAHF:
                if (floatAH)
                {
                    // Greater, less, equal and unordered, respectively.
                    a.mov(Auxiliary, 2);
                    a.cinc(Auxiliary, Auxiliary, CondCode::kMI);
                    a.mov(CV, 0x42);
                    a.csel(Auxiliary, CV, Auxiliary, CondCode::kEQ);
                    a.mov(CV, 0x47);
                    a.csel(Auxiliary, CV, Auxiliary, CondCode::kVS);
                    a.bfi(w0, Auxiliary, 8, 8);
                    return;
                }
                PackResult(a, true);
                a.bfi(w0, Flags, 8, 8);
                return;
            case ZYDIS_MNEMONIC_SAHF:
                a.mov(w8, 0xd5);
                a.and_(w8, w8, w0, lsr(8));
                a.orr(w8, w8, 2);
                a.bfi(Flags, w8, 0, 8);
                LoadResult(a, true);
                return;
            case ZYDIS_MNEMONIC_PUSHFD:
                PackResult(a);
                Push(Flags);
                FlushStack();
                return;
            case ZYDIS_MNEMONIC_POPFD:
                a.ldr(Flags, Stack(0));
                LoadResult(a);
                a.orr(Flags, Flags, 2);
                a.add(ESP, ESP, 4);
                return;
            case ZYDIS_MNEMONIC_PUSH:
                if (inst.operand_width != 32)
                {
                    break;
                }
                if (!StackPair(true))
                    Push(dst.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && dst.imm.value.u == 1 ? Written : Read(dst, w8));
                return;
            case ZYDIS_MNEMONIC_POP:
                if (inst.operand_width != 32)
                {
                    break;
                }
                if (dst.type == ZYDIS_OPERAND_TYPE_REGISTER && dst.reg.value != ZYDIS_REGISTER_ESP)
                {
                    if (StackPair(false) || PopReturn(Register(dst.reg.value)))
                        return;
                    const bool commit = !based && pending == 0 && EndsStackRun();
                    const auto slot = commit ? ptr_post(ESP.x(), 4) : Stack(0);
                    a.ldr(Register(dst.reg.value), slot);
                    Adjust(4, commit);
                    return;
                }
                a.ldr(w8, Stack(0));
                Adjust(4);
                FlushStack();
                Write(dst, w8);
                return;
            case ZYDIS_MNEMONIC_PUSHAD:
                for (unsigned i = 0; i < 8; ++i)
                {
                    a.str(w(i), Stack(-4 * int(i + 1)));
                }
                a.sub(ESP, ESP, 32);
                return;
            case ZYDIS_MNEMONIC_POPAD:
                for (unsigned i = 0; i < 8; ++i)
                {
                    if (i != 4)
                    {
                        a.ldr(w(i), Stack(28 - 4 * int(i)));
                    }
                }
                a.add(ESP, ESP, 32);
                return;
            case ZYDIS_MNEMONIC_LEAVE:
                a.mov(ESP, w5);
                a.ldr(w5, Stack(0));
                a.add(ESP, ESP, 4);
                return;
            case ZYDIS_MNEMONIC_ADD:
            case ZYDIS_MNEMONIC_ADC:
            case ZYDIS_MNEMONIC_SUB:
            case ZYDIS_MNEMONIC_SBB:
            case ZYDIS_MNEMONIC_CMP:
            case ZYDIS_MNEMONIC_INC:
            case ZYDIS_MNEMONIC_DEC:
            case ZYDIS_MNEMONIC_NEG:
            case ZYDIS_MNEMONIC_AND:
            case ZYDIS_MNEMONIC_OR:
            case ZYDIS_MNEMONIC_XOR:
            case ZYDIS_MNEMONIC_NOT:
            case ZYDIS_MNEMONIC_TEST:
            case ZYDIS_MNEMONIC_XCHG:
            case ZYDIS_MNEMONIC_XADD:
            case ZYDIS_MNEMONIC_CMPXCHG:
            case ZYDIS_MNEMONIC_BT:
            case ZYDIS_MNEMONIC_BTS:
            case ZYDIS_MNEMONIC_BTR:
            case ZYDIS_MNEMONIC_BTC:
                Binary(op, args);
                return;
            case ZYDIS_MNEMONIC_SHL:
            case ZYDIS_MNEMONIC_SHR:
            case ZYDIS_MNEMONIC_SAR:
            case ZYDIS_MNEMONIC_SHLD:
            case ZYDIS_MNEMONIC_SHRD:
            case ZYDIS_MNEMONIC_ROL:
            case ZYDIS_MNEMONIC_ROR:
            case ZYDIS_MNEMONIC_RCL:
            case ZYDIS_MNEMONIC_RCR:
                Shift(op, args);
                return;
            case ZYDIS_MNEMONIC_MUL:
            case ZYDIS_MNEMONIC_IMUL:
            case ZYDIS_MNEMONIC_DIV:
            case ZYDIS_MNEMONIC_IDIV:
                Product(op, args);
                return;
            default:
                if (Floating() || Vector())
                {
                    return;
                }
            }
            Stop(guest::StopReason::UnsupportedInstruction, ins.Address);
        }

        /// @param inputs A comparison and the moves before its branch.
        /// @param operandIndex Input that must remain available.
        /// @return Whether to protect the result from register or scratch writes.
        bool SaveComparison(std::span<const DecodedInstruction> inputs, unsigned operandIndex = 0)
        {
            if (inputs.size() == 1)
                return false;
            const auto& operand = inputs.front().Operands[operandIndex];
            if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                return false;
            if (operand.type != ZYDIS_OPERAND_TYPE_REGISTER || operand.size != 32)
                return true;
            // Only a full register can be consumed directly. A partial write
            // to that register also invalidates the original test value.
            for (const auto& move : inputs.subspan(1))
            {
                for (unsigned i = 0; i < move.Instruction.operand_count; ++i)
                {
                    const auto& arg = move.Operands[i];
                    if (arg.type == ZYDIS_OPERAND_TYPE_REGISTER && (arg.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
                        ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, arg.reg.value) == operand.reg.value)
                        return true;
                }
            }
            return false;
        }

        /// @param code Jcc, CMOVcc or SETcc opcode.
        /// @return Condition after SUBS. Byte parity has no NZCV counterpart.
        std::optional<CondCode> SubtractCondition(unsigned code)
        {
            static constexpr std::array conditions{
                CondCode::kVS, CondCode::kVC, CondCode::kLO, CondCode::kHS,
                CondCode::kEQ, CondCode::kNE, CondCode::kLS, CondCode::kHI,
                CondCode::kMI, CondCode::kPL, CondCode::kAL, CondCode::kAL,
                CondCode::kLT, CondCode::kGE, CondCode::kLE, CondCode::kGT
            };
            const auto condition = conditions[code & 15];
            if (condition == CondCode::kAL)
                return std::nullopt;
            return condition;
        }

        /// @param comparison Instruction producing the loop condition.
        /// @param jump Back edge to the block entry.
        /// @param live Flags read before being overwritten on re-entry.
        /// @return Native condition when the operands are safe to reuse on exit.
        std::optional<CondCode> LoopCondition(const DecodedInstruction& comparison, const DecodedInstruction& jump, unsigned live)
        {
            const auto& first = comparison.Operands[0];
            if (comparison.Instruction.mnemonic == ZYDIS_MNEMONIC_CMP && !(live & ArithmeticFlags))
            {
                const auto opcode = jump.Instruction.opcode;
                if (opcode >= 0x70 && opcode <= 0x8F)
                    return SubtractCondition(opcode);
            }
            if (first.type != ZYDIS_OPERAND_TYPE_REGISTER)
                return std::nullopt;
            const auto& second = comparison.Operands[1];
            if (comparison.Instruction.mnemonic == ZYDIS_MNEMONIC_TEST && !(live & ArithmeticFlags) &&
                second.type == ZYDIS_OPERAND_TYPE_REGISTER && first.reg.value == second.reg.value && jump.Instruction.mnemonic == ZYDIS_MNEMONIC_JNZ)
                return CondCode::kNE;
            if (first.size != 32)
                return std::nullopt;
            if (comparison.Instruction.mnemonic == ZYDIS_MNEMONIC_DEC && jump.Instruction.mnemonic == ZYDIS_MNEMONIC_JNZ && !(live & (ArithmeticFlags & ~ZYDIS_CPUFLAG_CF)))
                return CondCode::kNE;

            return std::nullopt;
        }

        /// @param block Body including the final conditional jump.
        /// @param live Flags needed on re-entry.
        /// @return A back edge that can use NZCV through intervening moves.
        std::optional<LoopBranch> FindLoop(std::span<const DecodedInstruction> block, unsigned live)
        {
            if (block.size() < 2)
                return std::nullopt;
            const auto& jump = block.back();
            if (jump.Instruction.meta.category != ZYDIS_CATEGORY_COND_BR || jump.IsBarrier() || jump.Ruled ||
                jump.GetNextAddress() + std::uint32_t(jump.Operands[0].imm.value.s) != block.front().Address)
                return std::nullopt;

            // MOV and LEA preserve NZCV but may overwrite a comparison input.
            // Scratch values from partial registers and memory only survive
            // an adjacent branch.
            for (unsigned i = unsigned(block.size()) - 1; i-- > 0;)
            {
                const auto& ins = block[i];
                if (ins.IsBarrier() || ins.Ruled)
                    break;
                if (ins.Instruction.mnemonic == ZYDIS_MNEMONIC_MOV || ins.Instruction.mnemonic == ZYDIS_MNEMONIC_LEA)
                    continue;
                const auto condition = LoopCondition(ins, jump, live);
                if (!condition)
                    break;
                const auto inputs = block.subspan(i, block.size() - i - 1);
                for (unsigned n = 0; n < ins.Instruction.operand_count_visible; ++n)
                    if (SaveComparison(inputs, n))
                        return std::nullopt;
                static_assert(Translator::MaxBlockInstructions <= 256);
                return LoopBranch{ static_cast<std::uint8_t>(i), *condition };
            }
            return std::nullopt;
        }

        /// @param block A loop with an eligible linked back edge.
        /// @param plan Actions for the load and optional store.
        void PlanByteLoop(std::span<const DecodedInstruction> block, std::span<FlagPlan> plan)
        {
            if (block.size() != 4 && block.size() != 5)
                return;
            const auto& load = block[0];
            const auto& step = block[block.size() - 3];
            const auto& test = block[block.size() - 2];
            const auto& dst = load.Operands[0];
            const auto& src = load.Operands[1];
            const auto& pointer = step.Operands[0];
            if (load.IsBarrier() || load.Ruled || load.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV ||
                load.Instruction.address_width != 32 || dst.type != ZYDIS_OPERAND_TYPE_REGISTER || dst.size != 8 ||
                src.type != ZYDIS_OPERAND_TYPE_MEMORY || src.mem.segment == ZYDIS_REGISTER_FS ||
                src.mem.index != ZYDIS_REGISTER_NONE || src.mem.disp.value)
                return;
            if (step.IsBarrier() || step.Ruled || step.Instruction.mnemonic != ZYDIS_MNEMONIC_INC ||
                pointer.type != ZYDIS_OPERAND_TYPE_REGISTER || pointer.size != 32 || pointer.reg.value != src.mem.base ||
                Register(dst.reg.value).id() == Register(src.mem.base).id() || test.Instruction.mnemonic != ZYDIS_MNEMONIC_TEST ||
                test.Operands[0].reg.value != dst.reg.value)
                return;
            if (block.size() == 4)
            {
                plan[0].Scan = ByteAction::Scan;
                return;
            }
            // For a copy, the extra instruction must store that same byte
            // through a fixed distance from the advancing pointer.
            const auto& store = block[1];
            const auto& out = store.Operands[0];
            const auto& value = store.Operands[1];
            if (store.IsBarrier() || store.Ruled || store.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV ||
                store.Instruction.address_width != 32 || out.type != ZYDIS_OPERAND_TYPE_MEMORY ||
                out.mem.base == ZYDIS_REGISTER_NONE || out.mem.base == ZYDIS_REGISTER_ESP || out.mem.segment == ZYDIS_REGISTER_FS ||
                out.mem.index != src.mem.base || out.mem.scale != 1 || out.mem.disp.value || out.mem.base == out.mem.index ||
                value.type != ZYDIS_OPERAND_TYPE_REGISTER || value.reg.value != dst.reg.value ||
                Register(value.reg.value).id() == Register(out.mem.base).id())
                return;
            plan[0].Scan = ByteAction::CopyLoad;
            plan[1].Scan = ByteAction::CopyStore;
        }

        /// @param move Candidate register copy or constant one.
        /// @param next Instruction consuming the copy.
        /// @param live Required flags after the operation.
        /// @return The original source for a three-operand AArch64 instruction.
        std::optional<std::uint8_t> CopyInput(const DecodedInstruction& move, const DecodedInstruction& next, unsigned live)
        {
            const auto& dst = next.Operands[0];
            const auto& right = next.Operands[1];
            if (move.IsBarrier() || move.Ruled || dst.type != ZYDIS_OPERAND_TYPE_REGISTER || dst.size != 32 ||
                move.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER || move.Operands[0].reg.value != dst.reg.value)
                return std::nullopt;

            switch (next.Instruction.mnemonic)
            {
            case ZYDIS_MNEMONIC_INC:
            case ZYDIS_MNEMONIC_DEC:
            case ZYDIS_MNEMONIC_NEG:
            case ZYDIS_MNEMONIC_NOT:
                break;
            case ZYDIS_MNEMONIC_IMUL:
                // Only the immediate form with the copy as its multiplicand.
                // One-operand IMUL implicitly reads EAX and overwrites EDX.
                if (next.Instruction.operand_count_visible != 3 || right.type != ZYDIS_OPERAND_TYPE_REGISTER || right.reg.value != dst.reg.value)
                    return std::nullopt;
                break;
            case ZYDIS_MNEMONIC_SHL:
            case ZYDIS_MNEMONIC_SHR:
            case ZYDIS_MNEMONIC_SAR:
            case ZYDIS_MNEMONIC_ROL:
            case ZYDIS_MNEMONIC_ROR:
                if (right.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? !(right.imm.value.u & 31) : (live || dst.reg.value == ZYDIS_REGISTER_ECX))
                    return std::nullopt;
                break;
            case ZYDIS_MNEMONIC_ADD:
            case ZYDIS_MNEMONIC_SUB:
            case ZYDIS_MNEMONIC_AND:
            case ZYDIS_MNEMONIC_OR:
            case ZYDIS_MNEMONIC_XOR:
                // The second input must not observe the skipped write, even
                // through its effective address or a faulting memory access.
                if (right.type != ZYDIS_OPERAND_TYPE_IMMEDIATE && (right.type != ZYDIS_OPERAND_TYPE_REGISTER || right.reg.value == dst.reg.value))
                    return std::nullopt;
                break;
            default:
                return std::nullopt;
            }
            const auto& src = move.Operands[1];
            if (src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value >= ZYDIS_REGISTER_EAX && src.reg.value <= ZYDIS_REGISTER_EDI)
                return Register(src.reg.value).id();
            if (src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && src.imm.value.u == 1)
                return Written.id();
            return std::nullopt;
        }

        /// @param before Instructions preceding a flag reader.
        /// @return Whether an FCMP setting integer flags survives to this point.
        bool ScalarCompare(std::span<const DecodedInstruction> before)
        {
            // The x87 comparison commonly pops one operand and discards
            // the other with FSTP ST0. That pop is a register rename.
            const auto& last = before.back();
            if (last.Instruction.mnemonic == ZYDIS_MNEMONIC_FSTP)
            {
                if (before.size() < 2 || last.Ruled || last.IsBarrier() || last.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
                    last.Operands[0].reg.value != ZYDIS_REGISTER_ST0)
                    return false;
                before = before.first(before.size() - 1);
            }
            const auto& ins = before.back();
            const auto op = ins.Instruction.mnemonic;
            return !ins.IsBarrier() && !ins.Ruled &&
                   (op == ZYDIS_MNEMONIC_COMISS || op == ZYDIS_MNEMONIC_UCOMISS || op == ZYDIS_MNEMONIC_FCOMI ||
                    op == ZYDIS_MNEMONIC_FCOMIP || op == ZYDIS_MNEMONIC_FUCOMI || op == ZYDIS_MNEMONIC_FUCOMIP);
        }

        /// @param test Potential consumer of a floating comparison byte.
        /// @return Whether the instruction tests AH with a constant mask.
        bool TestsAH(const DecodedInstruction& test)
        {
            return !test.Ruled && !test.IsBarrier() && test.Instruction.mnemonic == ZYDIS_MNEMONIC_TEST &&
                   test.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && test.Operands[0].reg.value == ZYDIS_REGISTER_AH &&
                   test.Operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
        }

        /// @param block Instructions through a parity or zero branch after TEST AH.
        /// @return Equivalent FCMP condition when the status transfer and
        /// the non-destructive test leave NZCV available.
        std::optional<CondCode> FloatTestCondition(std::span<const DecodedInstruction> block)
        {
            if (block.size() < 4)
                return std::nullopt;
            const auto& compare = block[block.size() - 4];
            const auto& status = block[block.size() - 3];
            const auto& test = block[block.size() - 2];
            if (compare.Ruled || compare.IsBarrier() || status.Ruled || status.IsBarrier() || !TestsAH(test))
                return std::nullopt;
            if (status.Instruction.mnemonic == ZYDIS_MNEMONIC_FNSTSW && status.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                switch (compare.Instruction.mnemonic)
                {
                case ZYDIS_MNEMONIC_FCOM:
                case ZYDIS_MNEMONIC_FCOMP:
                case ZYDIS_MNEMONIC_FCOMPP:
                case ZYDIS_MNEMONIC_FUCOM:
                case ZYDIS_MNEMONIC_FUCOMP:
                case ZYDIS_MNEMONIC_FUCOMPP:
                case ZYDIS_MNEMONIC_FICOM:
                case ZYDIS_MNEMONIC_FICOMP:
                case ZYDIS_MNEMONIC_FTST:
                    break;
                default:
                    return std::nullopt;
                }
            }
            else if (status.Instruction.mnemonic != ZYDIS_MNEMONIC_LAHF || !ScalarCompare(block.first(block.size() - 3)))
                return std::nullopt;

            const auto jump = block.back().Instruction.mnemonic;
            const auto mask = test.Operands[1].imm.value.u;
            if (jump == ZYDIS_MNEMONIC_JZ || jump == ZYDIS_MNEMONIC_JNZ)
            {
                // C0 alone means less or unordered. Including C3 admits
                // equality too. Both conditions survive the status read.
                if (mask != 1 && mask != 0x41)
                    return std::nullopt;
                const auto nonzero = mask == 1 ? CondCode::kLT : CondCode::kLE;
                return jump == ZYDIS_MNEMONIC_JNZ ? nonzero : arm::negate_cond(nonzero);
            }

            // CF/PF/ZF (or C0/C2/C3) are all set for unordered. Testing
            // two of them gives odd parity only for an ordered outcome.
            CondCode odd;
            switch (mask)
            {
            case 0x44:
                odd = CondCode::kEQ;
                break;
            case 0x05:
                odd = CondCode::kMI;
                break;
            case 0x41:
                odd = CondCode::kLS;
                break;
            default:
                return std::nullopt;
            }
            return jump == ZYDIS_MNEMONIC_JNP ? odd : arm::negate_cond(odd);
        }

        /// @param producer Comparison whose NZCV reaches the branch.
        /// @param jump Branch skipping a single assignment.
        /// @param live Guest flags read after both paths rejoin.
        /// @return Condition selecting the original destination value.
        std::optional<CondCode> KeepCondition(const DecodedInstruction& producer, const ZydisDecodedInstruction& jump, unsigned live)
        {
            const auto op = producer.Instruction.mnemonic;
            if (op == ZYDIS_MNEMONIC_CMP)
                return SubtractCondition(jump.opcode);
            if (op == ZYDIS_MNEMONIC_COMISS || op == ZYDIS_MNEMONIC_UCOMISS)
                return FloatCondition(jump.mnemonic);
            if (op != ZYDIS_MNEMONIC_TEST || live)
                return std::nullopt;
            const auto& left = producer.Operands[0];
            const auto& right = producer.Operands[1];
            if (right.type != ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                (left.type != ZYDIS_OPERAND_TYPE_REGISTER || left.reg.value != right.reg.value))
                return std::nullopt;
            // TST clears carry, so unsigned <= and > reduce to EQ and NE.
            if (jump.mnemonic == ZYDIS_MNEMONIC_JBE || jump.mnemonic == ZYDIS_MNEMONIC_JNBE)
                return jump.mnemonic == ZYDIS_MNEMONIC_JBE ? CondCode::kEQ : CondCode::kNE;
            return SubtractCondition(jump.opcode);
        }

        /// @param block Unmodified guest instruction boundaries.
        /// @param options Includes observer boundaries and the T2 switch.
        /// @param marks Keep stores with shared write marks on separate paths.
        /// @return Output flags needed before the next unconditional overwrite.
        std::array<FlagPlan, Translator::MaxBlockInstructions> LiveFlags(std::span<const DecodedInstruction> block, const Options& options, std::span<const WritePlan> marks)
        {
            const bool debug = options.Debug;
            std::array<FlagPlan, Translator::MaxBlockInstructions> after{};
            unsigned live = ArithmeticFlags;
            bool ruledTail = false;
            bool nextCall = false;
            for (auto i = block.size(); i-- > 0;)
            {
                const auto& ins = block[i];
                const auto& instruction = ins.Instruction;
                ruledTail |= ins.Ruled;
                // CMP already produces the conditions needed for a following
                // selection. Keep any flags observed after that selection.
                const auto category = instruction.meta.category;
                if (options.T2 && i && !debug && !ins.IsBarrier() && !ins.Ruled && (category == ZYDIS_CATEGORY_CMOV || category == ZYDIS_CATEGORY_SETCC))
                {
                    auto source = i - 1;
                    while (source && aarch64::PreservesComparison(block[source]))
                        --source;
                    const auto& prev = block[source];
                    const auto& lhs = prev.Operands[0];
                    const auto& rhs = prev.Operands[1];
                    const bool same = lhs.type == ZYDIS_OPERAND_TYPE_REGISTER && rhs.type == ZYDIS_OPERAND_TYPE_REGISTER && lhs.reg.value == rhs.reg.value;
                    // A zero test can mask the original register in place,
                    // including AH through BH. Other flags must be dead.
                    const bool zero = !live && (instruction.opcode & 14) == 4 && prev.Instruction.mnemonic == ZYDIS_MNEMONIC_TEST &&
                                      (same || rhs.type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
                    if (!prev.Ruled && !prev.IsBarrier() && (zero || prev.Instruction.mnemonic == ZYDIS_MNEMONIC_CMP))
                    {
                        after[i].Select = SubtractCondition(instruction.opcode);
                        after[source].Select = after[i].Select;
                    }
                }
                if (options.T2 && i && !debug && !ins.IsBarrier() && !ins.Ruled &&
                    (instruction.mnemonic == ZYDIS_MNEMONIC_SBB || instruction.mnemonic == ZYDIS_MNEMONIC_ADC) &&
                    ins.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER)
                {
                    const auto& prev = block[i - 1];
                    const auto op = prev.Instruction.mnemonic;
                    const bool add = instruction.mnemonic == ZYDIS_MNEMONIC_ADC;
                    const bool mask = !add && ins.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER && ins.Operands[0].reg.value == ins.Operands[1].reg.value;
                    if (!prev.IsBarrier() && !prev.Ruled && prev.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && prev.Operands[0].size == 32 &&
                        (mask ? !live : ins.Operands[0].size == 32) &&
                        (add ? op == ZYDIS_MNEMONIC_ADD : (op == ZYDIS_MNEMONIC_NEG || op == ZYDIS_MNEMONIC_SUB || op == ZYDIS_MNEMONIC_CMP)))
                    {
                        after[i].Select = after[i - 1].Select = add ? CondCode::kCS : CondCode::kCC;
                    }
                }
                if (options.T2 && i && !debug && !ins.IsBarrier() && !ins.Ruled && block[i - 1].Instruction.mnemonic == ZYDIS_MNEMONIC_MOV &&
                    (i < 2 || !aarch64::SkipsAssignment(block[i - 2], block[i - 1])))
                {
                    if (const auto input = CopyInput(block[i - 1], ins, live))
                        after[i - 1].CopySource = after[i].CopySource = input;
                }
                if (options.T2 && i && !debug && !ins.IsBarrier() && !ins.Ruled)
                {
                    // MADD discards the intermediate product and both sets of
                    // flags. An ADC may still consume the native carry directly.
                    if (!live && !after[i].Select && instruction.mnemonic == ZYDIS_MNEMONIC_ADD)
                    {
                        const auto& prev = block[i - 1];
                        const auto& dst = ins.Operands[0];
                        const auto& src = ins.Operands[1];
                        if (prev.Instruction.mnemonic == ZYDIS_MNEMONIC_IMUL && prev.Instruction.operand_count_visible > 1 &&
                            !prev.Ruled && !prev.IsBarrier() && dst.type == ZYDIS_OPERAND_TYPE_REGISTER && dst.size == 32 && dst.reg.value == prev.Operands[0].reg.value &&
                            (src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE || (src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value != dst.reg.value)))
                            after[i - 1].MultiplyAdd = after[i].MultiplyAdd = true;
                    }
                    if (!live && instruction.mnemonic == ZYDIS_MNEMONIC_LAHF && ScalarCompare(block.first(i)))
                    {
                        after[i].FloatAH = true;
                        if (i + 1 < block.size() && TestsAH(block[i + 1]) && block[i + 1].Operands[1].imm.value.u == 0x44)
                            after[i + 1].FloatAH = true;
                    }
                    if (category == ZYDIS_CATEGORY_COND_BR && ScalarCompare(block.first(i)))
                        after[i].Native = FloatCondition(instruction.mnemonic);
                    else if (i >= 3 && (instruction.mnemonic == ZYDIS_MNEMONIC_JP || instruction.mnemonic == ZYDIS_MNEMONIC_JNP || instruction.mnemonic == ZYDIS_MNEMONIC_JZ || instruction.mnemonic == ZYDIS_MNEMONIC_JNZ))
                    {
                        after[i].Native = FloatTestCondition(block.first(i + 1));
                        if (after[i].Native && block[i - 2].Instruction.mnemonic == ZYDIS_MNEMONIC_FNSTSW)
                            after[i - 3].TestStatus = after[i - 1].TestStatus = true;
                    }
                }
                unsigned preserved = 0;
                // A following overwrite makes EFLAGS dead only along the
                // fallthrough. Consume the result directly at the branch.
                if (i && !debug && !ins.Ruled && !ins.IsBarrier() && category == ZYDIS_CATEGORY_COND_BR)
                {
                    if (const auto source = aarch64::BranchSource(block.first(i + 1)))
                    {
                        const auto& producer = block[*source];
                        const auto op = producer.Instruction.mnemonic;
                        if (options.T2 && op == ZYDIS_MNEMONIC_TEST && i + 1 < block.size() &&
                            aarch64::SkipsFloatAdd(ins, block[i + 1]))
                        {
                            const auto& lhs = producer.Operands[0];
                            const auto& rhs = producer.Operands[1];
                            if (lhs.type == ZYDIS_OPERAND_TYPE_REGISTER && rhs.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                lhs.reg.value == rhs.reg.value && lhs.size == 32)
                            {
                                after[*source].SaveResult = SaveComparison(block.subspan(*source, i - *source));
                                after[i].SignCorrection = after[i + 1].SignCorrection = true;
                                after[i].Live = live;
                                continue;
                            }
                        }
                        if (options.T2 && i + 1 < block.size() && marks[i + 1].Mark == WritePlan::Kind::Own && aarch64::SkipsAssignment(ins, block[i + 1]))
                        {
                            // Only the fallthrough writes arithmetic flags. A
                            // later reader must see the right path's flags.
                            const auto update = block[i + 1].Instruction.mnemonic;
                            const bool move = update == ZYDIS_MNEMONIC_MOV || update == ZYDIS_MNEMONIC_MOVSS;
                            const bool dead = !after[i + 1].Live && !after[i + 1].Select;
                            if (const auto keep = KeepCondition(producer, instruction, live); keep && (move || dead))
                            {
                                // Both paths reach the same continuation, so only
                                // its actual flag reads survive the assignment.
                                after[i + 1].Guarded = true;
                                after[*source].Select = after[i].Select = after[i + 1].Select = keep;
                                after[i].Live = live;
                                continue;
                            }
                        }
                        if (op == ZYDIS_MNEMONIC_COMISS || op == ZYDIS_MNEMONIC_UCOMISS)
                        {
                            // Packing the guest flags leaves FCMP's NZCV intact.
                            auto& condition = live ? after[i].Native : after[i].Branch;
                            condition = FloatCondition(instruction.mnemonic);
                        }
                        else if (op == ZYDIS_MNEMONIC_DEC || op == ZYDIS_MNEMONIC_SUB)
                        {
                            // A ladder of DEC/JZ cases only needs CF between
                            // cases. SUB must produce it and DEC must keep it.
                            if (!(live & ~ZYDIS_CPUFLAG_CF))
                            {
                                after[i].Branch = CondCode::kEQ;
                                preserved = op == ZYDIS_MNEMONIC_DEC ? ZYDIS_CPUFLAG_CF : live;
                            }
                        }
                        else if (live)
                        {
                            // The zero-immediate shortcut emits no SUBS.
                            const auto& rhs = producer.Operands[1];
                            if (op == ZYDIS_MNEMONIC_CMP &&
                                (rhs.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || std::uint32_t(rhs.imm.value.u)))
                                after[i].Native = SubtractCondition(instruction.opcode);
                        }
                        else if (op == ZYDIS_MNEMONIC_CMP && instruction.mnemonic != ZYDIS_MNEMONIC_JZ)
                        {
                            const auto condition = SubtractCondition(instruction.opcode);
                            // Preserve AF at the CMP only if a scheduled
                            // move could replace an input. Large constants
                            // and narrow operands may use scratch registers.
                            if (*source + 1 != i)
                            {
                                const auto inputs = block.subspan(*source, i - *source);
                                const auto& rhs = producer.Operands[1];
                                if (SaveComparison(inputs) || SaveComparison(inputs, 1) ||
                                    (rhs.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && !arm::Utils::is_add_sub_imm(std::uint32_t(rhs.imm.value.u))))
                                    preserved = ZYDIS_CPUFLAG_AF;
                            }
                            after[*source].Select = condition;
                            after[i].Select = condition;
                            after[i].Branch = condition;
                        }
                        else
                        {
                            // TEST clears CF, so JBE/JNBE reduce to JZ/JNZ.
                            const auto jump = instruction.mnemonic;
                            if (jump == ZYDIS_MNEMONIC_JZ || jump == ZYDIS_MNEMONIC_JBE)
                                after[i].Branch = CondCode::kEQ;
                            else if (jump == ZYDIS_MNEMONIC_JNZ || jump == ZYDIS_MNEMONIC_JNBE)
                                after[i].Branch = CondCode::kNE;
                            else
                            {
                                // TEST clears OF, so JL and JGE only inspect the sign.
                                if (!ruledTail && (jump == ZYDIS_MNEMONIC_JS || jump == ZYDIS_MNEMONIC_JL))
                                    after[i].Sign = SignedTest::Negative;
                                else if (!ruledTail && (jump == ZYDIS_MNEMONIC_JNS || jump == ZYDIS_MNEMONIC_JNL))
                                    after[i].Sign = SignedTest::Nonnegative;
                                else
                                    after[i].Sign = SignedTest::Compare;
                                after[i].Branch = SubtractCondition(instruction.opcode);
                            }
                            auto& test = after[*source];
                            test.SaveResult = SaveComparison(block.subspan(*source, i - *source));
                            // A ruled tail can contain arbitrary amounts of code,
                            // beyond the short displacement of a bit branch.
                            const auto& mask = producer.Operands[1];
                            if (after[i].Sign == SignedTest::None && !test.SaveResult && !ruledTail && producer.Instruction.mnemonic == ZYDIS_MNEMONIC_TEST && mask.type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                                std::has_single_bit(std::uint32_t(mask.imm.value.u) & (0xffffffffu >> (32 - producer.Operands[0].size))))
                                test.BitBranch = after[i].BitBranch = true;
                        }
                    }
                }
                if (debug || ins.Ruled || EndsBlock(instruction))
                {
                    // Inline exits can restore the link on the taken edge.
                    // Shared out-of-line exits require it already restored.
                    const bool call = options.T2 && !debug && !ins.Ruled && category == ZYDIS_CATEGORY_CALL &&
                                      instruction.meta.branch_type != ZYDIS_BRANCH_TYPE_FAR;
                    after[i].AnotherCall = call && nextCall;
                    if (category != ZYDIS_CATEGORY_COND_BR || after[i].Branch)
                        nextCall = call;
                    live = ArithmeticFlags;
                }
                after[i].Live = live;
                if (const auto* f = instruction.cpu_flags)
                {
                    const bool shift = category == ZYDIS_CATEGORY_SHIFT || category == ZYDIS_CATEGORY_ROTATE;
                    const auto& count = ins.Operands[1];
                    const bool fixed = shift && ins.Operands[0].size == 32 && count.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (count.imm.value.u & 31);
                    if (category != ZYDIS_CATEGORY_STRINGOP && (!shift || fixed))
                    {
                        live &= ~(f->modified | f->set_0 | f->set_1);
                        // Logic operations deterministically clear the otherwise undefined AF.
                        if (category == ZYDIS_CATEGORY_LOGICAL && (f->undefined & ZYDIS_CPUFLAG_AF))
                            live &= ~ZYDIS_CPUFLAG_AF;
                    }
                    if (!after[i].Select && !after[i].FloatAH)
                        live |= f->tested;
                }
                if (after[i].Branch)
                    live = preserved;
                if (ins.IsBarrier() || ins.Ruled)
                {
                    nextCall = false;
                    live = ArithmeticFlags;
                }
            }
            if (options.T2 && !debug)
            {
                if (const auto loop = FindLoop(block, live))
                {
                    PlanByteLoop(block, after);
                    after[loop->Source].Live = 0;
                    after[loop->Source].Loop = loop;
                    after[block.size() - 1].Loop = loop;
                }
            }
            return after;
        }

        /// Initializes the private code holder without publishing it.
        /// @param runtime Destination runtime.
        /// @param entry Guest start address.
        /// @param options Translation mode.
        /// @return The partially assembled block.
        Assembled Start(JitRuntime& runtime, guest::Address entry, const Options& options)
        {
            Assembled result{};
            result.From = options;
            result.Code = std::make_unique<CodeHolder>();
            result.Code->init(runtime.environment());
            result.Translation.Entry = entry;
            result.Translation.Bypass = options.Bypass;
            result.Translation.Debug = options.Debug;
            result.Translation.T1 = options.T1;
            result.Translation.T2 = options.T2;
            return result;
        }
    }

    Result<std::optional<Assembled>> Translator::AssembleCall(guest::Address entry, const Options& options) const
    {
        auto result = Start(runtime, entry, options);
        result.BoundCall = true;
        EncodingErrors errors;
        result.Code->set_error_handler(&errors);
        Assembler a(result.Code.get());
        result.IndirectCheck = EmitIndirectEntry(a, entry);
        result.Translation.Instructions.emplace_back(0, entry);
        result.Translation.Changes.emplace_back(TranslationStage::Binding, entry, entry);
        StoreIP(a, entry);
        const auto* binding = bindings.Find(entry);
        Transfer(a, stubs.GetCallAddress(binding ? binding->GetTraits() : guest::BindingTraits{}));
        result.Translation.InstructionBytes = a.offset() - IndirectEntrySize;
        result.Code->reset_error_handler();
        if (errors.Failed)
        {
            return Fail(ErrorCode::Unsupported, std::format("cannot encode call at {:#x}: {}", entry, errors.Message));
        }
        return result;
    }

    Result<std::optional<Assembled>> Translator::Lower(guest::Address entry, const Options& options, const std::vector<DecodedInstruction>& decoded, BlockEnd end, std::span<const Ruling> rulings, magnum::T1Result t1, std::vector<DecodedInstruction> beforeT1) const
    {
        auto result = Start(runtime, entry, options);
        auto& block = result.Translation;
        block.Instructions.reserve(decoded.size() + end.Undecodable);
        EncodingErrors errors;
        result.Code->set_error_handler(&errors);
        Assembler a(result.Code.get());
        result.IndirectCheck = EmitIndirectEntry(a, entry);
        BlockBuilder builder(a, *this, image.GetFile(), result, decoded, stubs.GetExitAddress(), based, recordSpans.load(std::memory_order_relaxed));
        const auto marks = WritePlan::Plan(decoded);
        const auto live = LiveFlags(decoded, options, marks);
        std::vector<StackForwarding::Action> actions;
        if (options.T2)
        {
            actions = StackForwarding::Plan(decoded);
        }
        auto ruling = rulings.begin();
        for (unsigned i = 0; i < decoded.size() && !builder.HasEnded(); ++i)
        {
            const auto& ins = decoded[i];
            errors.Current = ins.Address;
            builder.Begin(i, marks[i], actions, live[i]);
            if (i == 0 && live[decoded.size() - 1].Loop)
                builder.PrepareLoop();
            if (ins.Hooked || options.Debug)
            {
                const auto start = builder.Position();
                EmitHook(a, stubs.GetHookAddress(), ins, options.Debug);
                if (ins.Hooked)
                {
                    block.Changes.emplace_back(TranslationStage::Hook, ins.Address, ins.Address).HostBytes = builder.Position() - start;
                }
            }
            if (ins.Watched)
            {
                const auto start = builder.Position();
                PackResult(a);
                block.PatchPoints.emplace_back(builder.Position(), ins.Address);
                a.nop();
                LoadResult(a);
                block.Changes.emplace_back(TranslationStage::Watch, ins.Address, ins.Address).HostBytes = builder.Position() - start;
            }
            if (ruling != rulings.end() && ruling->Index == i)
            {
                const auto& rule = *ruling++;
                if (!rule.Rule)
                {
                    builder.InlineLeaf(rule.ReturnValue, rule.InlineEnd);
                    continue;
                }
                if (builder.ApplyRule(*rule.Rule, rule.Count, rule.Name, rule.InlineEnd))
                {
                    i += rule.Count - 1;
                    continue;
                }
            }
            builder.Translate();
            // A fused pair begins at the MOV. Attribute the first native
            // instruction to it and any remaining work to the consumer.
            if (live[i].CopySource && ins.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV && builder.Position() > block.Instructions.back().first)
                block.Instructions.back().first += sizeof(std::uint32_t);
        }
        if (!builder.HasEnded())
        {
            if (end.Undecodable)
            {
                block.Instructions.emplace_back(builder.Position(), end.Address);
                if (watches.Contains(end.Address))
                {
                    PackResult(a);
                    block.PatchPoints.emplace_back(builder.Position(), end.Address);
                    a.nop();
                    LoadResult(a);
                }
                builder.Stop(guest::StopReason::UndecodableInstruction, end.Address);
            }
            else
            {
                builder.JumpTo(end.Address);
            }
        }
        builder.Finish(stubs.GetDirectMissAddress());
        result.Code->reset_error_handler();
        if (errors.Failed)
        {
            return Fail(ErrorCode::Unsupported, std::format("cannot encode {:#x}: {}", errors.At, errors.Message));
        }
        result.T1 = std::move(t1);
        if (activeDump.load(std::memory_order_relaxed))
        {
            result.Decoded = decoded;
            result.BeforeT1 = std::move(beforeT1);
        }
        return result;
    }

    void Translator::MeasureProbes(const Block& block, std::span<const DecodedInstruction> source, std::vector<guest::TranslationChange>& changes) const
    {
        CodeHolder code;
        code.init(runtime.environment());
        Assembler a(&code);
        for (const auto& ins : source)
        {
            const auto at = ins.Address;
            if (std::ranges::any_of(block.Changes, [at](const auto& mark)
            {
                return mark.First == at && mark.Stage == TranslationStage::Hook;
            }))
            {
                continue;
            }
            const auto start = a.offset();
            EmitHook(a, stubs.GetHookAddress(), ins, true);
            changes.insert(std::ranges::find(changes, at, &guest::TranslationChange::First), { TranslationStage::Probe, at, at, {}, std::uint8_t(a.offset() - start) });
        }
    }

    namespace
    {
        /// @param op Decoded register operand.
        /// @return Its NEON register. XMM0-XMM7 use Q0-Q7, MM0-MM7 use D16-D23.
        Vec VectorRegister(const ZydisDecodedOperand& op)
        {
            if (op.type != ZYDIS_OPERAND_TYPE_REGISTER)
            {
                return v28;
            }
            if (op.reg.value >= ZYDIS_REGISTER_MM0 && op.reg.value <= ZYDIS_REGISTER_MM7)
            {
                return q(16 + op.reg.value - ZYDIS_REGISTER_MM0);
            }
            if (op.reg.value >= ZYDIS_REGISTER_XMM0 && op.reg.value <= ZYDIS_REGISTER_XMM7)
            {
                return q(op.reg.value - ZYDIS_REGISTER_XMM0);
            }
            return v28;
        }

        /// Materializes a floating constant without a host call.
        /// @param a Destination assembler.
        /// @param out FP64 register.
        /// @param value Exact double.
        void Constant(Assembler& a, Vec out, double value)
        {
            a.mov(x16, std::bit_cast<std::uint64_t>(value));
            a.fmov(out, x16);
        }

        /// Truncates a scalar to a signed word or doubleword, using i386 indefinite
        /// for invalid inputs. FCVTZS already saturates negative overflow to that
        /// value. Compare the source in parallel to catch positive overflow and NaN.
        /// @param a Destination assembler.
        /// @param result W or X register for the converted value.
        /// @param value FP32 or FP64 input, pre-rounded for non-truncating operations.
        void ToInteger(Assembler& a, Gp result, Vec value)
        {
            const auto limit = value.size() == 4 ? s31 : d31;
            const unsigned bits = result.size() * 8;
            if (value.size() == 4)
                a.movi(v31.s2(), 0x4F, lsl(24));
            else
            {
                a.mov(x9, std::bit_cast<std::uint64_t>(bits == 64 ? 0x1p63 : 0x1p31));
                a.fmov(limit, x9);
            }
            a.fcvtzs(result, value);
            a.fcmp(value, limit);
            const Gp indefinite = bits == 64 ? x10 : w10;
            a.mov(indefinite, std::uint64_t{ 1 } << (bits - 1));
            a.csel(result, result, indefinite, CondCode::kLO);
        }
    }

    Gp BlockBuilder::TruncateFloat()
    {
        ToInteger(a, x8, fp.front());
        Release();
        return x8;
    }

    bool BlockBuilder::RewriteStack()
    {
        using Rewrite = StackForwarding::Rewrite;
        const auto& dst = decoded[index].Operands[0];
        const auto& src = decoded[index].Operands[1];
        const auto stash = s(24 + rewrite.Stash);
        switch (rewrite.Kind)
        {
        case Rewrite::None:
            return false;
        case Rewrite::Reuse:
            ++assembled.RebuiltLoads;
            Annotate(TranslationStage::Reuse);
            return true;
        case Rewrite::Convert:
            a.scvtf(stash, Register(src.reg.value));
            Annotate(TranslationStage::Convert);
            return true;
        case Rewrite::Stash:
        case Rewrite::StoreConverted:
            if (rewrite.Kind == Rewrite::Stash)
            {
                if (src.type == ZYDIS_OPERAND_TYPE_REGISTER && src.reg.value >= ZYDIS_REGISTER_XMM0)
                {
                    a.fmov(stash, VectorRegister(src).s());
                }
                else
                {
                    a.fmov(stash, Read(src, w8));
                }
            }
            a.str(stash, Access(dst, true));
            ++assembled.StashedStores;
            Annotate(TranslationStage::Stash);
            return true;
        case Rewrite::Rebuild: {
            // Build the halves independently. Adjacent unstashed lanes
            // need one D load, and ZIP1 combines two low lanes without
            // reading the old destination or touching a covered slot.
            bool addressed = false;
            const auto slot = [&](unsigned lane, unsigned bytes)
            {
                const auto offset = std::int32_t(src.mem.disp.value + 4 * lane);
                if (!based && FitsOffset(offset, bytes))
                    return ptr(ESP.x(), offset);
                if (!addressed)
                {
                    Memory(src);
                    addressed = true;
                }
                return ptr(x13, lane * 4);
            };
            const auto result = VectorRegister(dst);
            const auto memory = [&](unsigned lane)
            {
                return rewrite.Lanes[lane] == StackForwarding::FromMemory;
            };
            if (memory(0) && memory(1) && (memory(2) || memory(3)))
            {
                // A common XYZ plus scalar layout. Leave the final insert
                // for the stashed value to shorten its dependency chain.
                const unsigned saved = memory(2) ? 3 : 2;
                const unsigned other = saved ^ 1;
                a.ldr(w8, slot(other, 4));
                a.ldr(result.d(), slot(0, 8));
                a.ins(result.s(other), w8);
                a.ins(result.s(saved), v(24 + rewrite.Lanes[saved]).s(0));
            }
            else
            {
                const auto scalar = [&](unsigned lane)
                {
                    if (!memory(lane))
                        return v(24 + rewrite.Lanes[lane]);
                    a.ldr(s(28 + lane), slot(lane, 4));
                    return v(28 + lane);
                };
                const auto half = [&](unsigned lane)
                {
                    const auto pair = v(28 + lane);
                    if (memory(lane) && memory(lane + 1))
                        a.ldr(pair.d(), slot(lane, 8));
                    else
                    {
                        const auto low = scalar(lane);
                        const auto high = scalar(lane + 1);
                        a.zip1(pair.s2(), low.s2(), high.s2());
                    }
                    return pair;
                };
                const auto low = half(0);
                const auto high = half(2);
                a.zip1(result.d2(), low.d2(), high.d2());
            }
            ++assembled.RebuiltLoads;
            Annotate(TranslationStage::Rebuild);
            return true;
        }
        }
        return false;
    }

    void BlockBuilder::ConditionalAssignment()
    {
        const auto& ins = decoded[index];
        const auto& dst = ins.Operands[0];
        const auto& src = ins.Operands[1];
        const bool load = src.type == ZYDIS_OPERAND_TYPE_MEMORY;
        if (!load && dst.type != ZYDIS_OPERAND_TYPE_MEMORY)
        {
            const auto out = Register(dst.reg.value);
            const auto op = ins.Instruction.mnemonic;
            if (op == ZYDIS_MNEMONIC_INC)
                a.csinc(out, out, out, *selection);
            else if (op == ZYDIS_MNEMONIC_XOR)
                a.csel(out, out, wzr, *selection);
            else if (op == ZYDIS_MNEMONIC_ADD)
            {
                if (src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                    Offset(w8, out, std::int32_t(src.imm.value.s));
                else
                    a.add(w8, out, Register(src.reg.value));
                a.csel(out, out, w8, *selection);
            }
            else
                a.csel(out, out, Read(src, w8), *selection);
            return;
        }

        // Skip the address calculation, access and dirty marks together.
        // Neither an address nor a stored lane is available on both paths.
        const auto join = a.new_label();
        a.b(*selection, join);
        if (ins.Instruction.mnemonic == ZYDIS_MNEMONIC_MOVSS)
        {
            if (load)
                a.ldr(VectorRegister(dst).s(), Access(src));
            else
            {
                const auto address = Access(dst, true);
                a.str(VectorRegister(src).s(), address);
                Mark(dst, address);
            }
        }
        else if (load)
            Load(Register(dst.reg.value), Access(src), 32);
        else
            Write(dst, Read(src, w8));
        a.bind(join);
        globalAddress.reset();
        offsetAfter = 0;
        scalarStore = 0;
    }

    bool BlockBuilder::StorePair()
    {
        if (pairedStore && pairedStore == index)
            return true;
        if (!block.T2 || block.Debug || index + 1 == decoded.size() || rewrite.Kind != StackForwarding::Rewrite::None || nextRewrite)
            return false;
        const auto slot = [](const DecodedInstruction& ins)
        {
            const auto& dst = ins.Operands[0];
            return !ins.IsBarrier() && !ins.Ruled && ins.Instruction.mnemonic == ZYDIS_MNEMONIC_MOVSS &&
                   ins.Instruction.address_width == 32 && dst.type == ZYDIS_OPERAND_TYPE_MEMORY && dst.size == 32 &&
                   dst.mem.segment == ZYDIS_REGISTER_SS && dst.mem.base == ZYDIS_REGISTER_ESP && dst.mem.index == ZYDIS_REGISTER_NONE;
        };
        const auto& first = decoded[index];
        const auto& second = decoded[index + 1];
        if (!slot(first) || !slot(second))
            return false;
        const auto x = first.Operands[0].mem.disp.value;
        const auto y = second.Operands[0].mem.disp.value;
        const auto lower = std::min(x, y);
        if ((x != y + 4 && y != x + 4) || lower % 4 || lower < -256 || lower > 252)
            return false;
        const auto low = VectorRegister((x < y ? first : second).Operands[1]).s();
        const auto high = VectorRegister((x < y ? second : first).Operands[1]).s();
        if (based)
            a.add(x13, Base, ESP.x());
        a.stp(low, high, ptr(based ? x13 : ESP.x(), static_cast<std::int32_t>(lower)));
        pairedStore = index + 1;
        return true;
    }

    std::optional<Gp> BlockBuilder::ForwardInteger(const ZydisDecodedOperand& load) const
    {
        if (!index || !block.T2 || block.Debug || decoded[index].IsBarrier() || decoded[index].Ruled || decoded[index].Instruction.address_width != 32 ||
            load.mem.segment != ZYDIS_REGISTER_SS || load.mem.index != ZYDIS_REGISTER_NONE ||
            (load.mem.base != ZYDIS_REGISTER_ESP && !(framePointer && load.mem.base == ZYDIS_REGISTER_EBP)))
            return std::nullopt;

        const auto& prev = decoded[index - 1];
        if (prev.IsBarrier() || prev.Ruled || prev.Instruction.address_width != 32)
            return std::nullopt;
        const auto& dst = prev.Operands[0];
        const bool push = prev.Instruction.mnemonic == ZYDIS_MNEMONIC_PUSH && load.mem.base == ZYDIS_REGISTER_ESP && !load.mem.disp.value;
        if (!push && (prev.Instruction.mnemonic != ZYDIS_MNEMONIC_MOV || dst.type != ZYDIS_OPERAND_TYPE_MEMORY ||
                      dst.mem.base != load.mem.base || dst.mem.index != ZYDIS_REGISTER_NONE || dst.mem.segment != ZYDIS_REGISTER_SS ||
                      dst.mem.disp.value != load.mem.disp.value))
            return std::nullopt;
        // PUSH ESP saves the old stack pointer.
        const auto& src = prev.Operands[push ? 0 : 1];
        if (src.type != ZYDIS_OPERAND_TYPE_REGISTER || src.reg.value < ZYDIS_REGISTER_EAX || src.reg.value > ZYDIS_REGISTER_EDI || src.reg.value == ZYDIS_REGISTER_ESP)
            return std::nullopt;
        return Register(src.reg.value);
    }

    std::optional<Vec> BlockBuilder::ForwardScalar(const ZydisDecodedOperand& load) const
    {
        if (!scalarStore || index - scalarStore > 1 || !block.T2 || block.Debug || decoded[index].IsBarrier() || decoded[index].Ruled ||
            decoded[index].Instruction.address_width != 32 || load.mem.index != ZYDIS_REGISTER_NONE || load.mem.segment == ZYDIS_REGISTER_FS)
            return std::nullopt;

        const auto& store = decoded[scalarStore - 1];
        const auto& dst = store.Operands[0].mem;
        if (store.Operands[0].size != load.size || store.IsBarrier() || store.Ruled || store.Instruction.address_width != 32 || dst.index != ZYDIS_REGISTER_NONE || dst.segment == ZYDIS_REGISTER_FS)
            return std::nullopt;

        // A pointer to the same stack slot can appear on either side of the
        // transfer. Only a full-width LEA can establish that alias.
        const auto alias = [](const DecodedInstruction& lea, const auto& pointer, const auto& slot)
        {
            const auto& address = lea.Operands[1].mem;
            return lea.Instruction.mnemonic == ZYDIS_MNEMONIC_LEA && !lea.IsBarrier() && !lea.Ruled && lea.Instruction.address_width == 32 &&
                   lea.Operands[0].size == 32 && lea.Operands[0].reg.value == pointer.base && pointer.base != ZYDIS_REGISTER_ESP &&
                   address.base == ZYDIS_REGISTER_ESP && address.index == ZYDIS_REGISTER_NONE && address.disp.value + pointer.disp.value == slot.disp.value;
        };
        if (dst.base == ZYDIS_REGISTER_ESP && dst.segment == ZYDIS_REGISTER_SS)
        {
            if (load.mem.base == ZYDIS_REGISTER_ESP && load.mem.segment == ZYDIS_REGISTER_SS && dst.disp.value == load.mem.disp.value)
            {
                // EMMS does not modify the MMX data registers. The return
                // value is still in the stored lane after leaving MMX mode.
                const auto& prev = decoded[index - 1];
                if (index == scalarStore)
                    return storedLane;
                if (prev.IsBarrier() || prev.Ruled)
                    return std::nullopt;
                if (prev.Instruction.mnemonic == ZYDIS_MNEMONIC_EMMS)
                    return storedLane;
                // A comparison often loads its other operand between FSTP
                // and COMISS. MOVSS writes only its XMM destination.
                if (load.size == 32 && prev.Instruction.mnemonic == ZYDIS_MNEMONIC_MOVSS &&
                    prev.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER && VectorRegister(prev.Operands[0]).id() != storedLane.id())
                    return storedLane;
            }
            // The compiler schedules the LEA immediately before or after the store.
            if (index >= 2 && alias(decoded[index == scalarStore ? index - 2 : index - 1], load.mem, dst))
                return storedLane;
            return std::nullopt;
        }

        if (index != scalarStore || load.mem.base != ZYDIS_REGISTER_ESP || load.mem.segment != ZYDIS_REGISTER_SS)
            return std::nullopt;
        // Scalar returns can compute the output pointer before the final SSE arithmetic.
        for (unsigned i = index - 1; i && index - i <= 2;)
        {
            const auto& prev = decoded[--i];
            if (prev.IsBarrier() || prev.Ruled)
                break;
            const auto op = prev.Instruction.mnemonic;
            if (op == ZYDIS_MNEMONIC_ADDSS || op == ZYDIS_MNEMONIC_MULSS || op == ZYDIS_MNEMONIC_SUBSS || op == ZYDIS_MNEMONIC_DIVSS)
                continue;
            if (alias(prev, dst, load.mem))
                return storedLane;
            break;
        }
        return std::nullopt;
    }

    std::optional<Vec> BlockBuilder::StackBound(const ZydisDecodedOperand& src) const
    {
        if (!block.T2 || block.Debug || !scalarStore || decoded[index].Ruled || decoded[index].IsBarrier() ||
            src.mem.base != ZYDIS_REGISTER_ESP || src.mem.index != ZYDIS_REGISTER_NONE || src.mem.segment != ZYDIS_REGISTER_SS)
            return std::nullopt;

        // A clamp spills the two bounds and the value, reloads the value
        // and applies MAXSS then MINSS. Stop at any possible alias.
        std::bitset<8> changed;
        for (unsigned i = index; i && index - i < 5;)
        {
            const auto& ins = decoded[--i];
            const auto op = ins.Instruction.mnemonic;
            if (ins.IsBarrier() || ins.Ruled || (op != ZYDIS_MNEMONIC_MOVSS && op != ZYDIS_MNEMONIC_MAXSS && op != ZYDIS_MNEMONIC_MINSS))
                break;
            const auto& dst = ins.Operands[0];
            if (dst.type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                changed.set(VectorRegister(dst).id());
                continue;
            }
            if (dst.mem.base != ZYDIS_REGISTER_ESP || dst.mem.index != ZYDIS_REGISTER_NONE || dst.mem.segment != ZYDIS_REGISTER_SS)
                break;
            const auto delta = std::uint32_t(dst.mem.disp.value - src.mem.disp.value);
            const auto reg = VectorRegister(ins.Operands[1]);
            if (!delta && !changed[reg.id()])
                return reg;
            // Any displacement from -3 through +3 overlaps this dword.
            if (delta + 3 < 7)
                break;
        }
        return std::nullopt;
    }

    void BlockBuilder::MergeScalar(Vec out)
    {
        // Keep a chain in S29 and merge once. A memory operand, hook, watch
        // or rule must see the complete result of the previous instruction.
        if (block.T2 && !block.Debug && index + 1 < decoded.size())
        {
            auto cursor = index + 1;
            // A dot product can schedule a register copy and rotation
            // between additions. Both forms of the 0x39 shuffle leave
            // S29 untouched. Neither input may observe the partial sum.
            for (; cursor + 1 < decoded.size() && cursor <= index + 2; ++cursor)
            {
                const auto& ins = decoded[cursor];
                if (ins.IsBarrier() || ins.Ruled)
                    break;
                const auto op = ins.Instruction.mnemonic;
                if (op == ZYDIS_MNEMONIC_LEA)
                    continue;
                if (op != ZYDIS_MNEMONIC_MOVAPS && op != ZYDIS_MNEMONIC_MOVUPS &&
                    !(op == ZYDIS_MNEMONIC_SHUFPS && ins.Operands[2].imm.value.u == 0x39))
                    break;
                const auto& dst = ins.Operands[0];
                const auto& src = ins.Operands[1];
                if (dst.type != ZYDIS_OPERAND_TYPE_REGISTER || src.type != ZYDIS_OPERAND_TYPE_REGISTER ||
                    VectorRegister(dst).id() == out.id() || VectorRegister(src).id() == out.id())
                    break;
            }
            const auto& next = decoded[cursor];
            const auto op = next.Instruction.mnemonic;
            if (!next.Ruled && !next.IsBarrier() && next.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                (op == ZYDIS_MNEMONIC_ADDSS || op == ZYDIS_MNEMONIC_SUBSS || op == ZYDIS_MNEMONIC_MULSS || op == ZYDIS_MNEMONIC_DIVSS || op == ZYDIS_MNEMONIC_SQRTSS) &&
                VectorRegister(next.Operands[0]).id() == out.id())
            {
                scalarAt = cursor;
                return;
            }
        }
        a.ins(out.s(0), v29.s(0));
    }

    bool BlockBuilder::PackedMaximum() const
    {
        if (!block.T2 || block.Debug || index < 2 || index + 3 >= decoded.size())
            return false;
        const auto sequence = decoded.subspan(index - 2, 6);
        constexpr ZydisMnemonic ops[] = { ZYDIS_MNEMONIC_MOVD, ZYDIS_MNEMONIC_MOVD, ZYDIS_MNEMONIC_PCMPGTD,
                                          ZYDIS_MNEMONIC_PAND, ZYDIS_MNEMONIC_PANDN, ZYDIS_MNEMONIC_POR };
        for (unsigned i = 0; i < sequence.size(); ++i)
        {
            const auto& ins = sequence[i];
            if (ins.Instruction.mnemonic != ops[i] || ins.IsBarrier() || ins.Ruled || ins.Operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER)
                return false;
            const auto& src = ins.Operands[1];
            if (i == 3 || i == 5)
            {
                if (src.type != ZYDIS_OPERAND_TYPE_REGISTER)
                    return false;
            }
            else if (src.type != ZYDIS_OPERAND_TYPE_MEMORY || src.mem.segment != ZYDIS_REGISTER_SS || src.mem.base != ZYDIS_REGISTER_ESP || src.mem.index != ZYDIS_REGISTER_NONE)
                return false;
        }
        const auto first = sequence[0].Operands[0].reg.value;
        const auto second = sequence[1].Operands[0].reg.value;
        if (first == second || sequence[2].Operands[0].size != 64 || sequence[2].Operands[0].reg.value != first ||
            sequence[3].Operands[0].reg.value != second || sequence[3].Operands[1].reg.value != first ||
            sequence[4].Operands[0].reg.value != first || sequence[5].Operands[0].reg.value != first || sequence[5].Operands[1].reg.value != second)
            return false;
        return sequence[0].Operands[1].mem.disp.value == sequence[1].Operands[1].mem.disp.value &&
               sequence[2].Operands[1].mem.disp.value == sequence[4].Operands[1].mem.disp.value;
    }

    bool BlockBuilder::BroadcastsScalar() const
    {
        const auto& load = decoded[index];
        if (!block.T2 || block.Debug || index + 1 == decoded.size() || load.IsBarrier() || load.Ruled)
            return false;
        const auto& next = decoded[index + 1];
        const auto reg = load.Operands[0].reg.value;
        return next.Instruction.mnemonic == ZYDIS_MNEMONIC_SHUFPS && !next.IsBarrier() && !next.Ruled &&
               next.Operands[0].reg.value == reg && next.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
               next.Operands[1].reg.value == reg && !next.Operands[2].imm.value.u;
    }

    bool BlockBuilder::ForwardShuffle()
    {
        if (!block.T2 || block.Debug)
            return false;
        const auto dst = decoded[index].Operands[0].reg.value;
        const auto src = decoded[index].Operands[1].reg.value;
        // Dot products often schedule another copy or a scalar add between
        // the copy and the shuffle. Retain the copy across a scalar store
        // for fault visibility, but the shuffle still has equal inputs.
        bool keep = false;
        for (auto i = index + 1; i < decoded.size() && i <= index + 3; ++i)
        {
            const auto& next = decoded[i];
            const auto op = next.Instruction.mnemonic;
            const auto& left = next.Operands[0];
            const auto& right = next.Operands[1];
            if (next.Ruled || next.IsBarrier() || right.type != ZYDIS_OPERAND_TYPE_REGISTER)
                break;
            if (op == ZYDIS_MNEMONIC_MOVSS && left.type == ZYDIS_OPERAND_TYPE_MEMORY)
            {
                keep = true;
                continue;
            }
            if (left.type != ZYDIS_OPERAND_TYPE_REGISTER)
                break;
            if (op == ZYDIS_MNEMONIC_SHUFPS && left.reg.value == dst && right.reg.value == src)
            {
                singleSource.set(i);
                return !keep;
            }
            if (op != ZYDIS_MNEMONIC_MOVAPS && op != ZYDIS_MNEMONIC_MOVUPS && op != ZYDIS_MNEMONIC_ADDSS && op != ZYDIS_MNEMONIC_SHUFPS)
                break;
            if (left.reg.value == dst || left.reg.value == src || right.reg.value == dst)
                break;
        }
        return false;
    }

    /// @param step Candidate between two uses of a table.
    /// @return Whether this instruction uses only XMM registers and keeps Q30 and Q31.
    static bool ShuffleStep(const DecodedInstruction& step)
    {
        const auto op = step.Instruction.mnemonic;
        return !step.Ruled && !step.IsBarrier() && step.Operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
               step.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
               (op == ZYDIS_MNEMONIC_SHUFPS || op == ZYDIS_MNEMONIC_MOVAPS || op == ZYDIS_MNEMONIC_MULPS);
    }

    Vec BlockBuilder::ShuffleTable(std::uint8_t mask)
    {
        // Cross products alternate the two XYZ rotations. Keep their
        // tables in separate scratch registers across register-only
        // shuffles, copies and multiplies. Other lowerings can use both.
        const auto slot = mask & 1;
        const auto table = q(30 + slot);
        auto& after = tableAfter[slot];
        const auto& ins = decoded[index];
        const bool cache = block.T2 && !block.Debug && !ins.IsBarrier() && !ins.Ruled;
        if (!cache || !after || tableMask[slot] != mask ||
            !std::ranges::all_of(decoded.subspan(after, index - after), ShuffleStep))
        {
            std::array<std::byte, 16> indices;
            for (unsigned i = 0; i < indices.size(); ++i)
                indices[i] = std::byte(4 * ((mask >> (2 * (i / 4))) & 3) + i % 4);
            a.ldr(table, AddConstant(indices, 16));
        }
        after = cache ? index + 1 : 0;
        tableMask[slot] = mask;
        return table;
    }

    void BlockBuilder::RotateCopy(Vec input, std::uint8_t mask)
    {
        if (!block.T2 || block.Debug || decoded[index].IsBarrier() || decoded[index].Ruled)
            return;
        // Two identical XYZ rotations compose to the inverse rotation.
        // Emit it before overwriting the input, provided no intervening
        // instruction can observe or replace the copy destination.
        std::bitset<8> touched;
        touched.set(input.id());
        for (auto i = index + 1; i + 1 < decoded.size() && i <= index + 4; ++i)
        {
            const auto& ins = decoded[i];
            if (!ShuffleStep(ins))
                return;
            const auto out = VectorRegister(ins.Operands[0]);
            const auto src = VectorRegister(ins.Operands[1]);
            if (out.id() == input.id())
                return;
            if (ins.Instruction.mnemonic == ZYDIS_MNEMONIC_MOVAPS && src.id() == input.id() && !touched[out.id()])
            {
                const auto& next = decoded[i + 1];
                if (next.Instruction.mnemonic == ZYDIS_MNEMONIC_SHUFPS && ShuffleStep(next) &&
                    next.Operands[0].reg.value == ins.Operands[0].reg.value &&
                    next.Operands[1].reg.value == ins.Operands[1].reg.value && next.Operands[2].imm.value.u == mask)
                {
                    const auto inverse = ShuffleTable(mask == 0xC9 ? 0xD2 : 0xC9);
                    a.tbl(out.b16(), input.b16(), inverse.b16());
                    rotated.set(i + 1);
                    return;
                }
            }
            touched.set(out.id());
            touched.set(src.id());
        }
    }

    void BlockBuilder::Shuffle(Vec out, Vec in, std::uint8_t mask)
    {
        if (mask % 0x55 == 0)
            a.dup(out.s4(), in.s(mask & 3));
        else if (mask == 0xE4)
        {
            if (out.id() != in.id())
                a.mov(out.b16(), in.b16());
        }
        else if (mask == 0x39 || mask == 0x4E || mask == 0x93 || mask == 0x09 || mask == 0x42)
        {
            a.ext(out.b16(), in.b16(), in.b16(), 4 * (mask & 3));
            // These two reductions repeat lane zero after the rotation.
            if (mask == 0x09)
                a.ins(out.s(2), out.s(3));
            if (mask == 0x42)
                a.ins(out.s(1), out.s(2));
        }
        else
        {
            const auto table = ShuffleTable(mask);
            if (out.id() == in.id() && (mask == 0xC9 || mask == 0xD2))
                RotateCopy(in, mask);
            a.tbl(out.b16(), in.b16(), table.b16());
        }
    }

    bool BlockBuilder::Vector()
    {
        const auto& ins = decoded[index];
        const auto op = ins.Instruction.mnemonic;
        const auto& dst = ins.Operands[0];
        const auto& src = ins.Operands[1];
        const auto imm8 = std::uint8_t(ins.Operands[2].imm.value.u);
        const Vec out = VectorRegister(dst);
        Vec in = VectorRegister(src);
        const bool load = src.type == ZYDIS_OPERAND_TYPE_MEMORY;
        const bool store = dst.type == ZYDIS_OPERAND_TYPE_MEMORY;
        // Scalar A64 operations clear the rest of the destination. After a
        // scalar load or a zero idiom this is exactly the SSE register state.
        const bool clean = out.id() < 8 && scalarXmm[out.id()];
        if (out.id() < 8 && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE))
        {
            if ((op == ZYDIS_MNEMONIC_MOVSS && load) || op == ZYDIS_MNEMONIC_MOVD ||
                ((op == ZYDIS_MNEMONIC_XORPS || op == ZYDIS_MNEMONIC_PXOR) && out.id() == in.id()))
                scalarXmm.set(out.id());
            else if (op == ZYDIS_MNEMONIC_MOVAPS || op == ZYDIS_MNEMONIC_MOVUPS)
                scalarXmm[out.id()] = in.id() < 8 && scalarXmm[in.id()];
            else if (dst.size != 32)
                scalarXmm.reset(out.id());
        }
        switch (op)
        {
        case ZYDIS_MNEMONIC_LDMXCSR:
            a.ldr(w8, Memory(dst));
            a.str(w8, Field(offsetof(ThreadContext, MXCSR)));
            SetControl(a, w8);
            return true;
        case ZYDIS_MNEMONIC_STMXCSR:
            a.ldr(w8, Field(offsetof(ThreadContext, MXCSR)));
            Write(dst, w8);
            return true;
        case ZYDIS_MNEMONIC_MOVD:
            if (!load && !store)
            {
                if (out.id() == 28)
                    a.fmov(Register(dst.reg.value), in.s());
                else
                    a.fmov(out.s(), Register(src.reg.value));
                return true;
            }
            // Memory MOVD and MOVSS both transfer the low word and clear
            // the remaining vector bits on load.
            [[fallthrough]];
        case ZYDIS_MNEMONIC_MOVQ:
        case ZYDIS_MNEMONIC_MOVNTQ:
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVUPS:
        case ZYDIS_MNEMONIC_MOVDQA:
        case ZYDIS_MNEMONIC_MOVDQU:
        case ZYDIS_MNEMONIC_MOVNTPS:
        case ZYDIS_MNEMONIC_MOVSS:
        case ZYDIS_MNEMONIC_MOVLPS:
        case ZYDIS_MNEMONIC_MOVHPS:
            if (store)
            {
                if (dst.size == 32)
                {
                    scalarStore = index + 1;
                    storedLane = in.s();
                    if (StorePair())
                        return true;
                }
                else if (op == ZYDIS_MNEMONIC_MOVHPS || op == ZYDIS_MNEMONIC_MOVLPS)
                {
                    scalarStore = index + 1;
                    storedLane = in.d(op == ZYDIS_MNEMONIC_MOVHPS);
                }
                const auto address = Access(dst, true);
                if (op == ZYDIS_MNEMONIC_MOVHPS)
                {
                    a.umov(x8, in.d(1));
                    a.str(x8, address);
                }
                else if (dst.size == 32)
                {
                    a.str(in.s(), address);
                }
                else if (dst.size == 64)
                {
                    a.str(in.d(), address);
                }
                else
                {
                    a.str(in.q(), address);
                }
                Mark(dst, address);
            }
            else if (load)
            {
                if (src.size == 32)
                {
                    if (const auto reg = ForwardInteger(src))
                    {
                        if (BroadcastsScalar())
                        {
                            a.dup(out.s4(), *reg);
                            broadcast = index + 1;
                        }
                        else
                            a.fmov(out.s(), *reg);
                        return true;
                    }
                    if (const auto lane = ForwardScalar(src))
                    {
                        if (BroadcastsScalar())
                        {
                            a.dup(out.s4(), lane->s(0));
                            broadcast = index + 1;
                        }
                        else if (!clean || out.id() != lane->id())
                            a.fmov(out.s(), *lane);
                        return true;
                    }
                }
                if (op == ZYDIS_MNEMONIC_MOVLPS || op == ZYDIS_MNEMONIC_MOVHPS)
                {
                    const auto lane = out.d(op == ZYDIS_MNEMONIC_MOVHPS);
                    if (const auto saved = ForwardScalar(src))
                        a.ins(lane, *saved);
                    else
                    {
                        a.ldr(x8, Access(src));
                        a.ins(lane, x8);
                    }
                    return true;
                }
                const auto address = Access(src);
                if (src.size == 32)
                {
                    if (!address.has_index() && !address.offset() && BroadcastsScalar())
                    {
                        a.ld1r(out.s4(), address);
                        broadcast = index + 1;
                    }
                    else
                        a.ldr(out.s(), address);
                }
                else if (src.size == 64)
                {
                    a.ldr(out.d(), address);
                }
                else
                {
                    a.ldr(out.q(), address);
                }
            }
            else if (op == ZYDIS_MNEMONIC_MOVSS)
            {
                a.ins(out.s(0), in.s(0));
            }
            else if (op == ZYDIS_MNEMONIC_MOVQ)
            {
                a.fmov(out.d(), in.d());
            }
            else if (out.id() != in.id() && !ForwardShuffle())
            {
                a.mov(out.b16(), in.b16());
            }
            return true;
        case ZYDIS_MNEMONIC_MOVHLPS:
            a.ins(out.d(0), in.d(1));
            return true;
        case ZYDIS_MNEMONIC_MOVLHPS:
            a.ins(out.d(1), in.d(0));
            return true;
        case ZYDIS_MNEMONIC_PINSRW:
            a.ins(out.h(imm8 & (dst.size / 16 - 1)), Read(src, w8));
            return true;
        case ZYDIS_MNEMONIC_PEXTRW:
            a.umov(w8, in.h(imm8 & (src.size / 16 - 1)));
            Write(dst, w8);
            return true;
        case ZYDIS_MNEMONIC_CVTSI2SS:
            a.scvtf(clean ? out.s() : s29, Read(src, w8));
            if (!clean)
                MergeScalar(out);
            return true;
        case ZYDIS_MNEMONIC_MOVMSKPS:
            // Pack each pair of sign bits into the low two bits of a doubleword.
            a.ushr(v29.s4(), in.s4(), 31);
            a.usra(v29.d2(), v29.d2(), 31);
            a.fmov(w8, s29);
            a.umov(w9, v29.s(2));
            a.orr(Register(dst.reg.value), w8, w9, lsl(2));
            return true;
        case ZYDIS_MNEMONIC_PMOVMSKB: {
            // Fold 1, 2 and 4 bits at a time. Each doubleword ends with
            // its eight sign bits in the low byte, in original lane order.
            const auto result = Register(dst.reg.value);
            a.ushr(v29.b16(), in.b16(), 7);
            a.usra(v29.h8(), v29.h8(), 7);
            a.usra(v29.s4(), v29.s4(), 14);
            a.usra(v29.d2(), v29.d2(), 28);
            if (src.size == 64)
                a.umov(result, v29.b(0));
            else
            {
                a.umov(w8, v29.b(0));
                a.umov(w9, v29.b(8));
                a.orr(result, w8, w9, lsl(8));
            }
            return true;
        }
        default:
            break;
        }
        if (index < packedEnd)
            return true;
        const bool bound = op == ZYDIS_MNEMONIC_MINSS || op == ZYDIS_MNEMONIC_MAXSS;
        if (bound)
        {
            auto rhs = in.s();
            if (load)
            {
                if (const auto saved = StackBound(src))
                    rhs = saved->s();
                else
                    a.ldr(rhs, Access(src));
            }
            // A strict ordered comparison selects the source on ties and NaNs.
            a.fcmp(out.s(), rhs);
            a.fcsel(clean ? out.s() : s29, out.s(), rhs, op == ZYDIS_MNEMONIC_MINSS ? CondCode::kMI : CondCode::kGT);
            if (!clean)
                a.ins(out.s(0), v29.s(0));
            return true;
        }
        if (load)
        {
            if (src.size == 32)
            {
                if (const auto lane = ForwardScalar(src))
                    in = *lane;
                else
                    a.ldr(s28, Access(src));
            }
            else if (src.size == 64)
                a.ldr(d28, Access(src));
            else if (src.size == 128)
                a.ldr(q28, Access(src));
            else
                return false;
        }
        const bool scalar = dst.size == 32;
        const bool scalarPending = scalarAt && scalarAt == index;
        const auto first = scalarPending ? s29 : (scalar ? out.s() : out.s4());
        const auto second = scalarPending && in.id() == out.id() ? s29 : (scalar ? in.s() : in.s4());
        const bool direct = clean && op != ZYDIS_MNEMONIC_CMPSS;
        const auto result = scalar ? (direct ? out.s() : s29) : out.s4();
        const bool wide = dst.size == 128;
        const auto bytes = wide ? out.b16() : out.b8();
        const auto other = wide ? in.b16() : in.b8();
        switch (op)
        {
        case ZYDIS_MNEMONIC_COMISS:
        case ZYDIS_MNEMONIC_UCOMISS:
            a.fcmp(out.s(), in.s());
            if (flagsLive)
                CompareFlags(a, false);
            return true;
        case ZYDIS_MNEMONIC_CVTSS2SI:
        case ZYDIS_MNEMONIC_CVTTSS2SI: {
            Vec value = in.s();
            if (op == ZYDIS_MNEMONIC_CVTSS2SI)
            {
                a.frinti(s29, value);
                value = s29;
            }
            ToInteger(a, Register(dst.reg.value), value);
            return true;
        }
        case ZYDIS_MNEMONIC_CVTPI2PS:
            a.scvtf(v29.s2(), in.s2());
            a.ins(out.d(0), v29.d(0));
            return true;
        case ZYDIS_MNEMONIC_CVTPS2PI:
        case ZYDIS_MNEMONIC_CVTTPS2PI: {
            Vec values = in.s2();
            if (op == ZYDIS_MNEMONIC_CVTPS2PI)
            {
                a.frinti(v29.s2(), values);
                values = v29.s2();
            }
            // Use the same ordered upper bound as ToInteger on both MMX lanes.
            a.movi(v31.s2(), 0x4F, lsl(24));
            a.fcmgt(v30.s2(), v31.s2(), values);
            a.fcvtzs(out.s2(), values);
            a.movi(v31.s2(), 0x80, lsl(24));
            a.bif(out.b8(), v31.b8(), v30.b8());
            return true;
        }
        case ZYDIS_MNEMONIC_ADDSS:
        case ZYDIS_MNEMONIC_ADDPS:
            a.fadd(result, first, second);
            break;
        case ZYDIS_MNEMONIC_SUBSS:
        case ZYDIS_MNEMONIC_SUBPS:
            a.fsub(result, first, second);
            break;
        case ZYDIS_MNEMONIC_MULSS:
        case ZYDIS_MNEMONIC_MULPS:
            a.fmul(result, first, second);
            break;
        case ZYDIS_MNEMONIC_DIVSS:
        case ZYDIS_MNEMONIC_DIVPS:
            a.fdiv(result, first, second);
            break;
        case ZYDIS_MNEMONIC_SQRTSS:
        case ZYDIS_MNEMONIC_SQRTPS:
            a.fsqrt(result, second);
            break;
        case ZYDIS_MNEMONIC_RSQRTSS:
        case ZYDIS_MNEMONIC_RSQRTPS:
        case ZYDIS_MNEMONIC_RCPSS:
        case ZYDIS_MNEMONIC_RCPPS: {
            const auto divisor = scalar ? s30 : v30.s4();
            if (op == ZYDIS_MNEMONIC_RSQRTSS || op == ZYDIS_MNEMONIC_RSQRTPS)
            {
                a.fsqrt(divisor, second);
            }
            else
            {
                a.mov(v30.b16(), in.b16());
            }
            a.fmov(v31.s4(), 1.0f);
            a.fdiv(result, scalar ? s31 : v31.s4(), divisor);
            break;
        }
        case ZYDIS_MNEMONIC_MINPS:
        case ZYDIS_MNEMONIC_MAXPS:
            if (op == ZYDIS_MNEMONIC_MINPS)
                a.fcmgt(v29.s4(), in.s4(), out.s4());
            else
                a.fcmgt(v29.s4(), out.s4(), in.s4());
            a.bif(out.b16(), in.b16(), v29.b16());
            return true;
        case ZYDIS_MNEMONIC_CMPSS:
        case ZYDIS_MNEMONIC_CMPPS:
            switch (imm8 & 3)
            {
            case 0:
                a.fcmeq(v29.s4(), out.s4(), in.s4());
                break;
            case 1:
                a.fcmgt(v29.s4(), in.s4(), out.s4());
                break;
            case 2:
                a.fcmge(v29.s4(), in.s4(), out.s4());
                break;
            case 3:
                a.fcmeq(v29.s4(), out.s4(), out.s4());
                a.fcmeq(v30.s4(), in.s4(), in.s4());
                a.and_(v29.b16(), v29.b16(), v30.b16());
                break;
            }
            if (((imm8 & 4) != 0) != ((imm8 & 3) == 3))
            {
                a.not_(v29.b16(), v29.b16());
            }
            if (!scalar)
            {
                a.mov(out.b16(), v29.b16());
            }
            break;
        case ZYDIS_MNEMONIC_ANDNPS:
        case ZYDIS_MNEMONIC_PANDN:
            a.bic(bytes, other, bytes);
            return true;
        case ZYDIS_MNEMONIC_ANDPS:
        case ZYDIS_MNEMONIC_PAND:
            a.and_(bytes, bytes, other);
            return true;
        case ZYDIS_MNEMONIC_ORPS:
        case ZYDIS_MNEMONIC_POR:
            a.orr(bytes, bytes, other);
            return true;
        case ZYDIS_MNEMONIC_XORPS:
        case ZYDIS_MNEMONIC_PXOR:
            a.eor(bytes, bytes, other);
            return true;
        case ZYDIS_MNEMONIC_UNPCKLPS:
            a.zip1(out.s4(), out.s4(), in.s4());
            return true;
        case ZYDIS_MNEMONIC_UNPCKHPS:
            a.zip2(out.s4(), out.s4(), in.s4());
            return true;
        case ZYDIS_MNEMONIC_SHUFPS:
            if ((index && index == broadcast) || rotated[index])
                return true;
            [[fallthrough]];
        case ZYDIS_MNEMONIC_PSHUFD:
        case ZYDIS_MNEMONIC_PSHUFW:
            if (op == ZYDIS_MNEMONIC_PSHUFW)
            {
                for (unsigned i = 0; i < 4; ++i)
                {
                    a.ins(v29.h(i), in.h((imm8 >> (i * 2)) & 3));
                }
                a.fmov(out.d(), d29);
            }
            else if (op == ZYDIS_MNEMONIC_PSHUFD || out.id() == in.id() || singleSource[index])
            {
                Shuffle(out, in, imm8);
            }
            else if (imm8 == 0x39)
            {
                // [a1, a2, b3, b0]. EXT already supplies three lanes.
                a.ext(out.b16(), out.b16(), in.b16(), 4);
                a.ins(out.s(2), in.s(3));
            }
            else if (imm8 == 0x94)
            {
                // UNPCKHPS b, a already put a2 in b1. Only b2 is new.
                if (block.T2 && index && !block.Debug && !ins.IsBarrier() && !ins.Ruled && !load)
                {
                    const auto& prev = decoded[index - 1];
                    if (!prev.IsBarrier() && !prev.Ruled && prev.Instruction.mnemonic == ZYDIS_MNEMONIC_UNPCKHPS &&
                        prev.Operands[0].reg.value == src.reg.value && prev.Operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                        prev.Operands[1].reg.value == dst.reg.value)
                    {
                        a.ins(out.s(3), in.s(2));
                        return true;
                    }
                }
                // [a0, a1, b1, b2]. Insert the middle pair together.
                a.ext(v29.b16(), in.b16(), in.b16(), 4);
                a.ins(out.d(1), v29.d(0));
            }
            else
            {
                for (unsigned i = 0; i < 4; ++i)
                {
                    const auto from = op == ZYDIS_MNEMONIC_SHUFPS && i < 2 ? out : in;
                    a.ins(v29.s(i), from.s((imm8 >> (i * 2)) & 3));
                }
                a.mov(out.b16(), v29.b16());
            }
            return true;
        default:
            return Packed(op, out, in, wide);
        }
        if (scalar && !direct)
            MergeScalar(out);
        return true;
    }

    bool BlockBuilder::Packed(ZydisMnemonic op, Vec out, Vec in, bool wide)
    {
        const auto b = wide ? out.b16() : out.b8();
        const auto h = wide ? out.h8() : out.h4();
        const auto words = wide ? out.s4() : out.s2();
        const auto longs = wide ? out.d2() : out.d();
        const auto rb = wide ? in.b16() : in.b8();
        const auto rh = wide ? in.h8() : in.h4();
        const auto rw = wide ? in.s4() : in.s2();
        const auto rl = wide ? in.d2() : in.d();
        switch (op)
        {
        case ZYDIS_MNEMONIC_PADDB:
            a.add(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PADDW:
            a.add(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PADDD:
            a.add(words, words, rw);
            break;
        case ZYDIS_MNEMONIC_PADDQ:
            a.add(longs, longs, rl);
            break;
        case ZYDIS_MNEMONIC_PSUBB:
            a.sub(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PSUBW:
            a.sub(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PSUBD:
            a.sub(words, words, rw);
            break;
        case ZYDIS_MNEMONIC_PSUBQ:
            a.sub(longs, longs, rl);
            break;
        case ZYDIS_MNEMONIC_PADDSB:
            a.sqadd(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PADDSW:
            a.sqadd(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PADDUSB:
            a.uqadd(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PADDUSW:
            a.uqadd(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PSUBSB:
            a.sqsub(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PSUBSW:
            a.sqsub(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PSUBUSB:
            a.uqsub(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PSUBUSW:
            a.uqsub(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PCMPEQB:
            a.cmeq(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PCMPEQW:
            a.cmeq(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PCMPEQD:
            a.cmeq(words, words, rw);
            break;
        case ZYDIS_MNEMONIC_PCMPGTB:
            a.cmgt(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PCMPGTW:
            a.cmgt(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PCMPGTD:
            if (PackedMaximum())
            {
                // Keep the masked copy in the second register. The maximum
                // itself need not wait for the comparison or either mask.
                const auto copy = VectorRegister(decoded[index + 1].Operands[0]);
                a.cmgt(v29.s2(), words, rw);
                a.smax(words, words, rw);
                a.and_(copy.b8(), copy.b8(), v29.b8());
                packedEnd = index + 4;
                return true;
            }
            a.cmgt(words, words, rw);
            break;
        case ZYDIS_MNEMONIC_PMAXSW:
            a.smax(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PMINSW:
            a.smin(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PMAXUB:
            a.umax(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PMINUB:
            a.umin(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PAVGB:
            a.urhadd(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PAVGW:
            a.urhadd(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PUNPCKLBW:
            a.zip1(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PUNPCKHBW:
            a.zip2(b, b, rb);
            break;
        case ZYDIS_MNEMONIC_PUNPCKLWD:
            a.zip1(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PUNPCKHWD:
            a.zip2(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PUNPCKLDQ:
            a.zip1(words, words, rw);
            break;
        case ZYDIS_MNEMONIC_PUNPCKHDQ:
            a.zip2(words, words, rw);
            break;
        case ZYDIS_MNEMONIC_PMULLW:
            a.mul(h, h, rh);
            break;
        case ZYDIS_MNEMONIC_PMULHW:
        case ZYDIS_MNEMONIC_PMULHUW:
        case ZYDIS_MNEMONIC_PMADDWD:
            if (op == ZYDIS_MNEMONIC_PMULHUW)
            {
                a.umull(v29.s4(), out.h4(), in.h4());
            }
            else
            {
                a.smull(v29.s4(), out.h4(), in.h4());
            }
            if (wide)
            {
                if (op == ZYDIS_MNEMONIC_PMULHUW)
                {
                    a.umull2(v30.s4(), h, rh);
                }
                else
                {
                    a.smull2(v30.s4(), h, rh);
                }
            }
            if (op == ZYDIS_MNEMONIC_PMADDWD)
            {
                a.addp(out.s4(), v29.s4(), wide ? v30.s4() : v29.s4());
            }
            else
            {
                a.shrn(out.h4(), v29.s4(), 16);
                if (wide)
                {
                    a.shrn2(out.h8(), v30.s4(), 16);
                }
            }
            break;
        case ZYDIS_MNEMONIC_PSADBW:
            a.uabd(b, b, rb);
            a.uaddlp(h, b);
            a.uaddlp(words, h);
            a.uaddlp(wide ? out.d2() : out.d(), words);
            break;
        case ZYDIS_MNEMONIC_PACKSSDW:
        case ZYDIS_MNEMONIC_PACKSSWB:
        case ZYDIS_MNEMONIC_PACKUSWB:
            if (!wide)
            {
                a.ins(out.d(1), in.d(0));
                if (op == ZYDIS_MNEMONIC_PACKSSDW)
                {
                    a.sqxtn(out.h4(), out.s4());
                }
                else if (op == ZYDIS_MNEMONIC_PACKSSWB)
                {
                    a.sqxtn(out.b8(), out.h8());
                }
                else
                {
                    a.sqxtun(out.b8(), out.h8());
                }
            }
            else
            {
                if (op == ZYDIS_MNEMONIC_PACKSSDW)
                {
                    a.sqxtn(v29.h4(), words);
                    a.sqxtn2(v29.h8(), rw);
                }
                else if (op == ZYDIS_MNEMONIC_PACKSSWB)
                {
                    a.sqxtn(v29.b8(), h);
                    a.sqxtn2(v29.b16(), rh);
                }
                else
                {
                    a.sqxtun(v29.b8(), h);
                    a.sqxtun2(v29.b16(), rh);
                }
                a.mov(b, v29.b16());
            }
            break;
        case ZYDIS_MNEMONIC_PSLLW:
        case ZYDIS_MNEMONIC_PSLLD:
        case ZYDIS_MNEMONIC_PSLLQ:
        case ZYDIS_MNEMONIC_PSRLW:
        case ZYDIS_MNEMONIC_PSRLD:
        case ZYDIS_MNEMONIC_PSRLQ:
        case ZYDIS_MNEMONIC_PSRAW:
        case ZYDIS_MNEMONIC_PSRAD: {
            const auto& src = decoded[index].Operands[1];
            const bool left = op == ZYDIS_MNEMONIC_PSLLW || op == ZYDIS_MNEMONIC_PSLLD || op == ZYDIS_MNEMONIC_PSLLQ;
            if (src.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            {
                a.mov(w8, std::min<std::uint64_t>(64, src.imm.value.u));
            }
            else
            {
                a.fmov(x8, in.d());
                a.mov(w9, 64);
                a.cmp(x8, x9);
                a.csel(w8, w8, w9, CondCode::kLO);
            }
            if (!left)
            {
                a.neg(w8, w8);
            }
            a.dup(v29.b16(), w8);
            if (op == ZYDIS_MNEMONIC_PSRAW)
            {
                a.sshl(h, h, wide ? v29.h8() : v29.h4());
            }
            else if (op == ZYDIS_MNEMONIC_PSRAD)
            {
                a.sshl(words, words, wide ? v29.s4() : v29.s2());
            }
            else if (op == ZYDIS_MNEMONIC_PSLLW || op == ZYDIS_MNEMONIC_PSRLW)
            {
                a.ushl(h, h, wide ? v29.h8() : v29.h4());
            }
            else if (op == ZYDIS_MNEMONIC_PSLLD || op == ZYDIS_MNEMONIC_PSRLD)
            {
                a.ushl(words, words, wide ? v29.s4() : v29.s2());
            }
            else
            {
                a.ushl(longs, longs, wide ? v29.d2() : d29);
            }
            break;
        }
        default:
            return false;
        }
        return true;
    }

    void BlockBuilder::NormalizeFP()
    {
        CommitStatus();
        // Resolve parallel register copies cycle by cycle. A balanced group
        // (including the usual FLD, arithmetic, FSTP) generates no copies.
        for (unsigned i = 0; i < fp.size(); ++i)
        {
            if (fp[i].id() == i + 8)
            {
                continue;
            }
            a.fmov(d31, d(i + 8));
            unsigned next = i;
            while (fp[next].id() != i + 8)
            {
                const unsigned source = fp[next].id() - 8;
                a.fmov(d(next + 8), fp[next]);
                fp[next] = d(next + 8);
                next = source;
            }
            a.fmov(d(next + 8), d31);
            fp[next] = d(next + 8);
        }
    }

    void BlockBuilder::Precision(Vec value)
    {
        // Direct3D's 0x007F mode: the priority walk in BLACK compares a live
        // result with its stored float. See FloatingPointTest::X87Precision.
        // Round the significand to nearest-even without narrowing the exponent.
        const Label done = a.new_label();
        a.tst(Status, 0x300u << ControlShift);
        a.b_ne(done);
        // Leave NaN payloads alone. Infinities and signed zero already
        // have a zero fraction and survive the integer rounding unchanged.
        a.fcmp(value, value);
        a.shl(d29, value, 34);
        a.b_vs(done);
        // Bit 29 is the least significant retained bit. Subtract one
        // before rounding up when it is even, so exact ties round down.
        a.cmge(d29, d29, 0);
        a.add(value, value, d29);
        a.urshr(value, value, 29);
        a.shl(value, value, 29);
        a.bind(done);
    }

    Vec BlockBuilder::Round(Vec value)
    {
        const Label done = a.new_label();
        const Label directed = a.new_label();
        a.ubfx(w8, Status, ControlShift + 10, 2);
        a.cbnz(w8, directed);
        a.frintn(d29, value);
        a.b(done);
        a.bind(directed);
        a.frintz(d29, value);
        a.frintm(d30, value);
        a.cmp(w8, 1);
        a.fcsel(d29, d30, d29, CondCode::kEQ);
        a.frintp(d30, value);
        a.cmp(w8, 2);
        a.fcsel(d29, d30, d29, CondCode::kEQ);
        a.bind(done);
        return d29;
    }

    namespace
    {
        /// Decodes a ten-byte memory operand into a normal FP64 register.
        /// No extended-precision arithmetic is needed in translated code.
        /// @param a Destination assembler.
        /// @param out FP64 value.
        /// @param offset Byte offset from X13.
        void LoadReal(Assembler& a, Vec out, int offset)
        {
            a.ldr(x8, ptr(x13, offset));
            a.ldrh(w9, ptr(x13, offset + 8));
            a.lsr(x8, x8, 11);
            a.bfc(x8, 52, 1);
            a.and_(w10, w9, 0x7fff);
            a.mov(w11, 16383 - 1023);
            a.sub(w11, w10, w11);
            a.cmp(w10, 0);
            a.csel(w11, wzr, w11, CondCode::kEQ);
            a.bfi(x8, x11, 52, 11);
            a.lsr(w9, w9, 15);
            a.bfi(x8, x9, 63, 1);
            a.fmov(out, x8);
        }

        /// Writes a double at the i386 memory boundary.
        /// @param a Destination assembler.
        /// @param value FP64 value.
        /// @param offset Byte offset from X13.
        void StoreReal(Assembler& a, Vec value, int offset)
        {
            a.fmov(x8, value);
            a.ubfx(x9, x8, 52, 11);
            a.lsl(x10, x8, 11);
            a.mov(w11, 16383 - 1023);
            a.add(w11, w9, w11);
            a.cmp(w9, 0);
            a.csel(w11, wzr, w11, CondCode::kEQ);
            a.cset(w12, CondCode::kNE);
            a.bfi(x10, x12, 63, 1);
            a.lsr(x8, x8, 63);
            a.bfi(w11, w8, 15, 1);
            a.str(x10, ptr(x13, offset));
            a.strh(w11, ptr(x13, offset + 8));
        }
    }

    Vec BlockBuilder::ReadFP(const ZydisDecodedOperand& operand, bool integer, Vec out)
    {
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER)
        {
            return fp[operand.reg.value - ZYDIS_REGISTER_ST0];
        }
        // i386 has no integer-register source for FILD. Keep the stack
        // write but convert its source directly when the slot is unchanged.
        if (integer && operand.size == 32)
        {
            if (const auto reg = ForwardInteger(operand))
            {
                a.scvtf(out, *reg);
                return out;
            }
        }
        if (!integer && operand.size == 32)
        {
            if (const auto lane = ForwardScalar(operand))
            {
                a.fcvt(out, *lane);
                return out;
            }
        }
        const Mem address = operand.size == 80 ? Memory(operand) : Access(operand);
        if (integer)
        {
            if (operand.size == 16)
            {
                a.ldrsh(w8, address);
            }
            else
            {
                a.ldr(operand.size == 64 ? x8 : w8, address);
            }
            a.scvtf(out, operand.size == 64 ? x8 : w8);
        }
        else if (operand.size == 32)
        {
            a.ldr(out.s(), address);
            a.fcvt(out, out.s());
        }
        else if (operand.size == 80)
        {
            LoadReal(a, out, 0);
        }
        else
        {
            a.ldr(out, address);
        }
        return out;
    }

    void BlockBuilder::Environment(ZydisMnemonic op, const ZydisDecodedOperand& memory)
    {
        CommitStatus();
        Memory(memory);
        if (op == ZYDIS_MNEMONIC_FRSTOR || op == ZYDIS_MNEMONIC_FLDENV)
        {
            a.ldrh(w8, ptr(x13));
            a.ldrh(Status, ptr(x13, 4));
            a.bfi(Status, w8, ControlShift, 16);
            if (op == ZYDIS_MNEMONIC_FRSTOR)
            {
                for (unsigned i = 0; i < 8; ++i)
                {
                    LoadReal(a, fp[i], 28 + i * 10);
                }
            }
            return;
        }
        a.lsr(w8, Status, ControlShift);
        a.uxth(w9, Status);
        a.stp(w8, w9, ptr(x13));
        a.stp(xzr, xzr, ptr(x13, 8));
        a.str(wzr, ptr(x13, 24));
        if (op == ZYDIS_MNEMONIC_FNSAVE)
        {
            for (unsigned i = 0; i < 8; ++i)
            {
                StoreReal(a, fp[i], 28 + i * 10);
            }
            a.mov(Status, 0x37fu << ControlShift);
        }
        Mark(memory);
    }

    bool BlockBuilder::Floating()
    {
        const auto& ins = decoded[index];
        const auto op = ins.Instruction.mnemonic;
        const auto& first = ins.Operands[0];
        const auto& second = ins.Operands[1];
        const auto top = fp[0];
        const bool pair = ins.Instruction.operand_count_visible == 2;
        const auto& input = pair ? second : first;
        switch (op)
        {
        case ZYDIS_MNEMONIC_FLD:
        case ZYDIS_MNEMONIC_FILD: {
            if (first.type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                const auto value = ReadFP(first, false);
                a.fmov(Allocate(), value);
            }
            else
                ReadFP(first, op == ZYDIS_MNEMONIC_FILD, Allocate());
            return true;
        }
        case ZYDIS_MNEMONIC_FLD1:
            a.fmov(Allocate(), 1.0);
            return true;
        case ZYDIS_MNEMONIC_FLDZ:
            a.fmov(Allocate(), xzr);
            return true;
        case ZYDIS_MNEMONIC_FLDPI:
            Constant(a, Allocate(), std::numbers::pi);
            return true;
        case ZYDIS_MNEMONIC_FLDL2E:
            Constant(a, Allocate(), std::numbers::log2e);
            return true;
        case ZYDIS_MNEMONIC_FLDLN2:
            Constant(a, Allocate(), std::numbers::ln2);
            return true;
        case ZYDIS_MNEMONIC_FLDL2T:
            Constant(a, Allocate(), std::numbers::ln10 * std::numbers::log2e);
            return true;
        case ZYDIS_MNEMONIC_FLDLG2:
            Constant(a, Allocate(), std::numbers::ln2 * std::numbers::log10e);
            return true;
        case ZYDIS_MNEMONIC_FLDENV:
        case ZYDIS_MNEMONIC_FNSTENV:
        case ZYDIS_MNEMONIC_FNSAVE:
        case ZYDIS_MNEMONIC_FRSTOR:
            Environment(op, first);
            return true;
        case ZYDIS_MNEMONIC_FNSTSW:
            CommitStatus();
            Write(first, Status);
            return true;
        case ZYDIS_MNEMONIC_FNSTCW:
            a.lsr(w8, Status, ControlShift);
            Write(first, w8);
            return true;
        case ZYDIS_MNEMONIC_FLDCW:
            a.ldrh(w8, Memory(first));
            a.and_(w8, w8, 0x1fff);
            a.bfc(w8, 7, 1);
            a.orr(w8, w8, 64);
            a.bfi(Status, w8, ControlShift, 16);
            return true;
        case ZYDIS_MNEMONIC_FNINIT:
            a.mov(Status, 0x37fu << ControlShift);
            depthChange = 0;
            return true;
        case ZYDIS_MNEMONIC_FFREEP:
        case ZYDIS_MNEMONIC_FINCSTP:
            Release();
            return true;
        case ZYDIS_MNEMONIC_FDECSTP:
            Allocate();
            return true;
        // FFREE changes only the tag word. BLACK uses it to discard the
        // unused result at 0x0015ABC7 (USA), with no physical tags to clear here.
        case ZYDIS_MNEMONIC_FFREE:
        case ZYDIS_MNEMONIC_FNCLEX:
        case ZYDIS_MNEMONIC_FNOP:
            return true;
        case ZYDIS_MNEMONIC_FXCH:
            std::swap(fp[0], fp[first.reg.value - ZYDIS_REGISTER_ST0]);
            return true;
        case ZYDIS_MNEMONIC_FABS:
            a.fabs(top, top);
            return true;
        case ZYDIS_MNEMONIC_FCHS:
            a.fneg(top, top);
            return true;
        case ZYDIS_MNEMONIC_FSQRT:
            a.fsqrt(top, top);
            Precision(top);
            return true;
        case ZYDIS_MNEMONIC_FRNDINT:
            a.fmov(top, Round(top));
            return true;
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP:
        case ZYDIS_MNEMONIC_FSTPNCE:
            if (first.type == ZYDIS_OPERAND_TYPE_REGISTER)
            {
                const auto dest = fp[first.reg.value - ZYDIS_REGISTER_ST0];
                if (top.id() != dest.id())
                {
                    a.fmov(dest, top);
                }
            }
            else
            {
                const auto address = first.size == 80 ? Memory(first) : Access(first, true);
                if (first.size == 32)
                {
                    a.fcvt(s28, top);
                    a.str(s28, address);
                    scalarStore = index + 1;
                    storedLane = s28;
                }
                else if (first.size == 80)
                {
                    StoreReal(a, top, 0);
                }
                else
                {
                    a.str(top, address);
                }
                Mark(first, address);
            }
            if (op != ZYDIS_MNEMONIC_FST)
            {
                Release();
            }
            return true;
        case ZYDIS_MNEMONIC_FIST:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP:
            if (first.size == 16)
            {
                // There is no scalar 16-bit FCVTZS. The sign-extended round trip
                // also rejects NaNs and overflow in either direction.
                if (op == ZYDIS_MNEMONIC_FISTTP)
                    a.frintz(d29, top);
                else
                    Round(top);
                a.fcvtzs(w8, d29);
                a.sxth(w8, w8);
                a.scvtf(d31, w8);
                a.fcmp(d29, d31);
                a.mov(w10, 0x8000);
                a.csel(w8, w8, w10, CondCode::kEQ);
            }
            else
                ToInteger(a, first.size == 64 ? x8 : w8, op == ZYDIS_MNEMONIC_FISTTP ? top : Round(top));
            Write(first, first.size == 64 ? x8 : w8);
            if (op != ZYDIS_MNEMONIC_FIST)
            {
                Release();
            }
            return true;
        case ZYDIS_MNEMONIC_FXAM:
            a.fmov(x8, top);
            a.lsr(x9, x8, 63);
            a.bfi(Status, w9, 9, 1);
            a.ubfx(x9, x8, 52, 11);
            a.cmp(w9, 2047);
            a.cset(w10, CondCode::kEQ);
            a.bfi(Status, w10, 8, 1);
            a.lsl(x8, x8, 1);
            a.cmp(x8, 0);
            a.cset(w11, CondCode::kEQ);
            a.bfi(Status, w11, 14, 1);
            a.orr(w10, w10, w11);
            a.eor(w10, w10, 1);
            a.bfi(Status, w10, 10, 1);
            return true;
        case ZYDIS_MNEMONIC_FCOM:
        case ZYDIS_MNEMONIC_FCOMP:
        case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FUCOM:
        case ZYDIS_MNEMONIC_FUCOMP:
        case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FCOMI:
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMI:
        case ZYDIS_MNEMONIC_FUCOMIP:
        case ZYDIS_MNEMONIC_FICOM:
        case ZYDIS_MNEMONIC_FICOMP:
        case ZYDIS_MNEMONIC_FTST: {
            const bool twice = op == ZYDIS_MNEMONIC_FCOMPP || op == ZYDIS_MNEMONIC_FUCOMPP;
            const bool integerFlags = op == ZYDIS_MNEMONIC_FCOMI || op == ZYDIS_MNEMONIC_FCOMIP || op == ZYDIS_MNEMONIC_FUCOMI || op == ZYDIS_MNEMONIC_FUCOMIP;
            if (op == ZYDIS_MNEMONIC_FTST)
            {
                a.fcmp(top, 0.0);
            }
            else if (twice)
            {
                a.fcmp(top, fp[1]);
            }
            else
            {
                a.fcmp(top, ReadFP(input, op == ZYDIS_MNEMONIC_FICOM || op == ZYDIS_MNEMONIC_FICOMP));
            }
            if (!integerFlags || flagsLive)
                CompareFlags(a, !integerFlags, testStatus);
            if (twice)
            {
                Release();
                Release();
            }
            else if (op == ZYDIS_MNEMONIC_FCOMP || op == ZYDIS_MNEMONIC_FUCOMP || op == ZYDIS_MNEMONIC_FCOMIP || op == ZYDIS_MNEMONIC_FUCOMIP || op == ZYDIS_MNEMONIC_FICOMP)
            {
                Release();
            }
            return true;
        }
        case ZYDIS_MNEMONIC_FCMOVB:
        case ZYDIS_MNEMONIC_FCMOVNB:
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVNBE:
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVNE:
        case ZYDIS_MNEMONIC_FCMOVU:
        case ZYDIS_MNEMONIC_FCMOVNU: {
            constexpr unsigned Conditions[] = { 2, 4, 6, 10 };
            const unsigned code = Conditions[ins.Instruction.raw.modrm.reg & 3] + (ins.Instruction.opcode & 1);
            a.cmp(Condition(code), 0);
            a.fcsel(top, ReadFP(second, false), top, CondCode::kNE);
            return true;
        }
        case ZYDIS_MNEMONIC_FADD:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FIADD:
        case ZYDIS_MNEMONIC_FMUL:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FIMUL:
        case ZYDIS_MNEMONIC_FSUB:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FISUB:
        case ZYDIS_MNEMONIC_FSUBR:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FISUBR:
        case ZYDIS_MNEMONIC_FDIV:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FIDIV:
        case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FIDIVR: {
            const auto dest = pair ? fp[first.reg.value - ZYDIS_REGISTER_ST0] : top;
            const bool integer = op == ZYDIS_MNEMONIC_FIADD || op == ZYDIS_MNEMONIC_FIMUL || op == ZYDIS_MNEMONIC_FISUB || op == ZYDIS_MNEMONIC_FISUBR || op == ZYDIS_MNEMONIC_FIDIV || op == ZYDIS_MNEMONIC_FIDIVR;
            const auto rhs = ReadFP(input, integer);
            if (op == ZYDIS_MNEMONIC_FADD || op == ZYDIS_MNEMONIC_FADDP || op == ZYDIS_MNEMONIC_FIADD)
            {
                a.fadd(dest, dest, rhs);
            }
            else if (op == ZYDIS_MNEMONIC_FMUL || op == ZYDIS_MNEMONIC_FMULP || op == ZYDIS_MNEMONIC_FIMUL)
            {
                a.fmul(dest, dest, rhs);
            }
            else if (op == ZYDIS_MNEMONIC_FSUB || op == ZYDIS_MNEMONIC_FSUBP || op == ZYDIS_MNEMONIC_FISUB)
            {
                a.fsub(dest, dest, rhs);
            }
            else if (op == ZYDIS_MNEMONIC_FSUBR || op == ZYDIS_MNEMONIC_FSUBRP || op == ZYDIS_MNEMONIC_FISUBR)
            {
                a.fsub(dest, rhs, dest);
            }
            else if (op == ZYDIS_MNEMONIC_FDIV || op == ZYDIS_MNEMONIC_FDIVP || op == ZYDIS_MNEMONIC_FIDIV)
            {
                a.fdiv(dest, dest, rhs);
            }
            else
            {
                a.fdiv(dest, rhs, dest);
            }
            Precision(dest);
            if (op == ZYDIS_MNEMONIC_FADDP || op == ZYDIS_MNEMONIC_FMULP || op == ZYDIS_MNEMONIC_FSUBP || op == ZYDIS_MNEMONIC_FSUBRP || op == ZYDIS_MNEMONIC_FDIVP || op == ZYDIS_MNEMONIC_FDIVRP)
            {
                Release();
            }
            return true;
        }
        default:
            return Function(op);
        }
    }

    void BlockBuilder::SineCosine(Vec x, Vec sine, Vec cosine)
    {
        constexpr double HalfPi = std::numbers::pi / 2;
        // Reduce to [-pi/4, pi/4] once, then evaluate the odd and even
        // series. The second term corrects the rounded double pi/2.
        Number(d29, 1 / HalfPi);
        a.fmul(d29, x, d29);
        a.frintn(d29, d29);
        a.fcvtzs(x8, d29);
        Number(d28, HalfPi);
        a.fmsub(x, d29, d28, x);
        Number(d28, 6.123233995736766e-17);
        a.fmsub(x, d29, d28, x);
        a.fmul(d28, x, x);
        const auto reciprocal = [](int n)
        {
            double term = (n & 2) ? -1 : 1;
            for (int j = 2; j <= n; ++j)
            {
                term /= j;
            }
            return term;
        };
        Polynomial(d29, d28, 7, [&](int i)
        {
            return reciprocal(2 * i + 1);
        });
        a.fmul(d29, d29, x);
        Polynomial(d30, d28, 7, [&](int i)
        {
            return reciprocal(2 * i);
        });
        a.tst(w8, 1);
        a.fcsel(d28, d29, d30, CondCode::kEQ);
        a.fcsel(d30, d30, d29, CondCode::kEQ);
        a.fneg(d29, d28);
        a.tst(w8, 2);
        a.fcsel(d28, d28, d29, CondCode::kEQ);
        a.add(w8, w8, 1);
        a.tst(w8, 2);
        a.fneg(d29, d30);
        a.fcsel(d30, d30, d29, CondCode::kEQ);
        a.bfc(Status, 10, 1);
        if (sine.id() != d28.id())
        {
            a.fmov(sine, d28);
        }
        if (cosine.id() != d30.id())
        {
            a.fmov(cosine, d30);
        }
    }

    bool BlockBuilder::Function(ZydisMnemonic op)
    {
        const auto x = fp[0];
        const auto y = fp[1];
        constexpr double HalfPi = std::numbers::pi / 2;
        constexpr double QuarterPi = HalfPi / 2;
        switch (op)
        {
        case ZYDIS_MNEMONIC_FSIN:
        case ZYDIS_MNEMONIC_FCOS:
        case ZYDIS_MNEMONIC_FSINCOS:
        case ZYDIS_MNEMONIC_FPTAN: {
            SineCosine(x, d28, d30);
            if (op == ZYDIS_MNEMONIC_FPTAN)
            {
                a.fdiv(x, d28, d30);
                a.fmov(Allocate(), 1.0);
            }
            else
            {
                a.fmov(x, op == ZYDIS_MNEMONIC_FCOS ? d30 : d28);
                if (op == ZYDIS_MNEMONIC_FSINCOS)
                {
                    a.fmov(Allocate(), d30);
                }
            }
            return true;
        }
        case ZYDIS_MNEMONIC_FPATAN: {
            // atan2(y,x). Fold by octant, then reduce around pi/4 so the
            // argument has magnitude at most tan(pi/8).
            a.fmov(x8, x);
            a.fmov(x9, y);
            a.fabs(d28, x);
            a.fabs(d29, y);
            a.fcmp(d29, d28);
            a.cset(w10, CondCode::kGT);
            a.fcsel(d30, d29, d28, CondCode::kGT);
            a.fcsel(d28, d28, d29, CondCode::kGT);
            a.fcmp(d30, 0.0);
            a.fdiv(d28, d28, d30);
            a.fmov(d29, xzr);
            a.fcsel(d28, d29, d28, CondCode::kEQ);
            Number(d29, std::numbers::sqrt2 - 1);
            a.fcmp(d28, d29);
            a.cset(w11, CondCode::kGT);
            a.fmov(d30, 1.0);
            a.fsub(d29, d28, d30);
            a.fadd(d30, d28, d30);
            a.fdiv(d29, d29, d30);
            a.fcsel(d28, d29, d28, CondCode::kGT);
            a.fmul(d29, d28, d28);
            Polynomial(d30, d29, 12, [](int i)
            {
                return (i & 1 ? -1.0 : 1.0) / (2 * i + 1);
            });
            a.fmul(d30, d30, d28);
            Number(d29, QuarterPi);
            a.fadd(d28, d30, d29);
            a.cmp(w11, 0);
            a.fcsel(d30, d30, d28, CondCode::kEQ);
            Number(d29, HalfPi);
            a.fsub(d28, d29, d30);
            a.cmp(w10, 0);
            a.fcsel(d30, d30, d28, CondCode::kEQ);
            Number(d29, std::numbers::pi);
            a.fsub(d28, d29, d30);
            a.cmp(x8, 0);
            a.fcsel(d30, d28, d30, CondCode::kMI);
            a.fneg(d28, d30);
            a.cmp(x9, 0);
            a.fcsel(y, d28, d30, CondCode::kMI);
            Release();
            return true;
        }
        case ZYDIS_MNEMONIC_FYL2X:
        case ZYDIS_MNEMONIC_FYL2XP1: {
            // log2(m * 2^e) = e + 2 * atanh((m-1)/(m+1)) / ln(2).
            a.fmov(d31, 1.0);
            if (op == ZYDIS_MNEMONIC_FYL2XP1)
            {
                a.fadd(x, x, d31);
            }
            a.fmov(x8, x);
            a.ubfx(x9, x8, 52, 11);
            a.sub(w9, w9, 1023);
            a.mov(w10, 1023);
            a.bfi(x8, x10, 52, 11);
            a.fmov(d28, x8);
            a.fsub(d29, d28, d31);
            a.fadd(d28, d28, d31);
            a.fdiv(d28, d29, d28);
            a.fmul(d29, d28, d28);
            Polynomial(d30, d29, 12, [](int i)
            {
                return (2 * std::numbers::log2e) / (2 * i + 1);
            });
            a.scvtf(d31, w9);
            a.fmadd(d30, d30, d28, d31);
            a.fcmp(x, 0.0);
            Number(d29, -std::numeric_limits<double>::infinity());
            a.fcsel(d30, d29, d30, CondCode::kEQ);
            Number(d29, std::numeric_limits<double>::quiet_NaN());
            a.fcsel(d30, d29, d30, CondCode::kMI);
            a.fmul(y, y, d30);
            Release();
            return true;
        }
        case ZYDIS_MNEMONIC_F2XM1:
            Number(d28, std::numbers::ln2);
            a.fmul(d28, x, d28);
            Polynomial(d29, d28, 13, [](int i)
            {
                double coefficient = 1;
                for (int n = 2; n <= i + 1; ++n)
                {
                    coefficient /= n;
                }
                return coefficient;
            });
            a.fmul(x, d28, d29);
            return true;
        case ZYDIS_MNEMONIC_FSCALE:
            a.fcvtzs(w8, y);
            a.add(w8, w8, 1023);
            a.cmp(w8, 0);
            a.csel(w8, w8, wzr, CondCode::kGT);
            a.mov(w9, 2047);
            a.cmp(w8, w9);
            a.csel(w8, w8, w9, CondCode::kLT);
            a.lsl(x8, x8, 52);
            a.fmov(d28, x8);
            a.fmul(x, x, d28);
            return true;
        case ZYDIS_MNEMONIC_FPREM:
        case ZYDIS_MNEMONIC_FPREM1:
            a.fdiv(d28, x, y);
            if (op == ZYDIS_MNEMONIC_FPREM)
            {
                a.frintz(d28, d28);
            }
            else
            {
                a.frintn(d28, d28);
            }
            a.fmsub(x, d28, y, x);
            a.fcvtzs(w8, d28);
            a.bfi(Status, w8, 9, 1);
            a.lsr(w8, w8, 1);
            a.bfi(Status, w8, 14, 1);
            a.lsr(w8, w8, 1);
            a.bfi(Status, w8, 8, 1);
            a.bfc(Status, 10, 1);
            return true;
        default:
            return false;
        }
    }
}
