#include "lower/amd64/Encoder.hpp"

#include "bil/Flags.hpp"
#include "execute/ThreadContext.hpp"
#include "execute/amd64/HostCall.hpp"
#include "lower/RecordedExit.hpp"
#include "lower/amd64/Host.hpp"
#include "lower/amd64/Instruction.hpp"
#include "memory/WriteWatch.hpp"
#include "support/Problem.hpp"
#include "translate/BlockLinker.hpp"

#include <bjit/Recompiler.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;

        constexpr std::int32_t FrameAlignment = 16;
        constexpr std::int32_t PageSize = 4096;

        constexpr std::int32_t aligned(std::size_t size) noexcept
        {
            return static_cast<std::int32_t>((size + FrameAlignment - 1) / FrameAlignment * FrameAlignment);
        }

        // The frame, up from RSP: the interpreter's frame, the exit a handler records, and
        // the cells, a spare one after the spill slots'.
        constexpr std::int32_t FrameOffset = 0;
        constexpr std::int32_t ExitOffset = FrameOffset + aligned(sizeof(bil::Frame));
        constexpr std::int32_t CellsOffset = ExitOffset + aligned(sizeof(bil::BlockExit));
        constexpr std::int32_t CellSize = sizeof(bil::Cell);

        // R14, which no edge has guest state in: the direct translator's scratch too, and
        // where an exit to a computed address finds it, which no code of the encoder's
        // between the copy that leaves it there and the exit may use.
        const x86::Gp Scratch = x86::r14;
        static_assert(ExitTarget.Class == RegisterClass::General && ExitTarget.Number == 14);
        // Where a handler returns the operation that runs next, or null where it ended the
        // block.
        const x86::Gp Returned = x86::rax;

        // As the direct translator's: a five-byte no-op, which a watch's jump replaces
        // whole.
        constexpr std::uint8_t PatchPoint[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };

        // A linkable jump: JMP rel32, its displacement at a multiple of four bytes, which
        // the linker stores whole; NOPs before it bring it there. See BlockLinker.
        constexpr std::uint8_t JumpByte = 0xE9;
        constexpr std::uint8_t NoOperationByte = 0x90;
        constexpr std::size_t LinkAlignment = 4;

        // asmjit's instruction for each of Code's, in its order.
        constexpr std::array<InstId, CodeCount> InstructionTable = {
            x86::Inst::kIdMov,
            x86::Inst::kIdMovzx,
            x86::Inst::kIdMov,
            x86::Inst::kIdAdd,
            x86::Inst::kIdSub,
            x86::Inst::kIdAnd,
            x86::Inst::kIdOr,
            x86::Inst::kIdXor,
            x86::Inst::kIdNot,
            x86::Inst::kIdNeg,
            x86::Inst::kIdCmp,
            x86::Inst::kIdTest,
            x86::Inst::kIdTest,
            x86::Inst::kIdLahf,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdShl,
            x86::Inst::kIdShr,
            x86::Inst::kIdSar,
            x86::Inst::kIdRol,
            x86::Inst::kIdRor,
            x86::Inst::kIdBt,
            x86::Inst::kIdAdc,
            x86::Inst::kIdSbb,
            x86::Inst::kIdMovsx,
            x86::Inst::kIdMovsx,
            x86::Inst::kIdMovsxd,
            x86::Inst::kIdImul,
            x86::Inst::kIdImul,
            x86::Inst::kIdPopcnt,
            x86::Inst::kIdShlx,
            x86::Inst::kIdShrx,
            x86::Inst::kIdSarx,
            x86::Inst::kIdMovss,
            x86::Inst::kIdMovsd,
            x86::Inst::kIdPshufd,
            x86::Inst::kIdAddss,
            x86::Inst::kIdSubss,
            x86::Inst::kIdMulss,
            x86::Inst::kIdDivss,
            x86::Inst::kIdSqrtss,
            x86::Inst::kIdRcpss,
            x86::Inst::kIdRsqrtss,
            x86::Inst::kIdMinss,
            x86::Inst::kIdMaxss,
            x86::Inst::kIdUcomiss,
            x86::Inst::kIdCvtsi2ss,
            x86::Inst::kIdCvttss2si,
            x86::Inst::kIdAddsd,
            x86::Inst::kIdSubsd,
            x86::Inst::kIdMulsd,
            x86::Inst::kIdDivsd,
            x86::Inst::kIdSqrtsd,
            x86::Inst::kIdRoundsd,
            x86::Inst::kIdUcomisd,
            x86::Inst::kIdCvtsi2sd,
            x86::Inst::kIdCvttsd2si,
            x86::Inst::kIdCvtss2sd,
            x86::Inst::kIdCvtsd2ss,
            x86::Inst::kIdMovss,
            x86::Inst::kIdMovss,
            x86::Inst::kIdMovsd,
            x86::Inst::kIdMovsd,
            x86::Inst::kIdMovups,
            x86::Inst::kIdMovups,
            x86::Inst::kIdMovd,
            x86::Inst::kIdMovq,
            x86::Inst::kIdMovd,
            x86::Inst::kIdMovq,
            x86::Inst::kIdPunpcklqdq,
            x86::Inst::kIdPxor,
            x86::Inst::kIdXor,
            x86::Inst::kIdAddps,
            x86::Inst::kIdSubps,
            x86::Inst::kIdMulps,
            x86::Inst::kIdDivps,
            x86::Inst::kIdSqrtps,
            x86::Inst::kIdRcpps,
            x86::Inst::kIdRsqrtps,
            x86::Inst::kIdMinps,
            x86::Inst::kIdMaxps,
            x86::Inst::kIdAndps,
            x86::Inst::kIdOrps,
            x86::Inst::kIdXorps,
            x86::Inst::kIdAndnps,
            x86::Inst::kIdCmpps,
            x86::Inst::kIdShufps,
            x86::Inst::kIdUnpcklps,
            x86::Inst::kIdUnpckhps,
            x86::Inst::kIdMovmskps,
            x86::Inst::kIdPaddb,
            x86::Inst::kIdPaddw,
            x86::Inst::kIdPaddd,
            x86::Inst::kIdPaddq,
            x86::Inst::kIdPsubb,
            x86::Inst::kIdPsubw,
            x86::Inst::kIdPsubd,
            x86::Inst::kIdPsubq,
            x86::Inst::kIdPmullw,
            x86::Inst::kIdPmulhw,
            x86::Inst::kIdPmulhuw,
            x86::Inst::kIdPmaddwd,
            x86::Inst::kIdPaddsb,
            x86::Inst::kIdPaddsw,
            x86::Inst::kIdPaddusb,
            x86::Inst::kIdPaddusw,
            x86::Inst::kIdPsubsb,
            x86::Inst::kIdPsubsw,
            x86::Inst::kIdPsubusb,
            x86::Inst::kIdPsubusw,
            x86::Inst::kIdPavgb,
            x86::Inst::kIdPavgw,
            x86::Inst::kIdPsadbw,
            x86::Inst::kIdPcmpeqb,
            x86::Inst::kIdPcmpeqw,
            x86::Inst::kIdPcmpeqd,
            x86::Inst::kIdPcmpgtb,
            x86::Inst::kIdPcmpgtw,
            x86::Inst::kIdPcmpgtd,
            x86::Inst::kIdPacksswb,
            x86::Inst::kIdPackssdw,
            x86::Inst::kIdPackuswb,
            x86::Inst::kIdPunpcklbw,
            x86::Inst::kIdPunpcklwd,
            x86::Inst::kIdPunpckldq,
            x86::Inst::kIdPunpckhbw,
            x86::Inst::kIdPunpckhwd,
            x86::Inst::kIdPunpckhdq,
            x86::Inst::kIdPunpckhqdq,
            x86::Inst::kIdPminsw,
            x86::Inst::kIdPmaxsw,
            x86::Inst::kIdPminub,
            x86::Inst::kIdPmaxub,
            x86::Inst::kIdPsllw,
            x86::Inst::kIdPslld,
            x86::Inst::kIdPsllq,
            x86::Inst::kIdPsrlw,
            x86::Inst::kIdPsrld,
            x86::Inst::kIdPsrlq,
            x86::Inst::kIdPsraw,
            x86::Inst::kIdPsrad,
            x86::Inst::kIdPshuflw,
            x86::Inst::kIdPextrw,
            x86::Inst::kIdPinsrw,
            x86::Inst::kIdCvtdq2ps,
            x86::Inst::kIdCvtps2dq,
            x86::Inst::kIdCvttps2dq,
            // Those of x87 values have no encoding: Stacking leaves none.
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdFld,
            x86::Inst::kIdFstp,
            x86::Inst::kIdFaddp,
            x86::Inst::kIdFsubp,
            x86::Inst::kIdFmulp,
            x86::Inst::kIdFdivp,
            x86::Inst::kIdFsqrt,
            x86::Inst::kIdFchs,
            x86::Inst::kIdFabs,
            x86::Inst::kIdFrndint,
            x86::Inst::kIdFild,
            x86::Inst::kIdFisttp,
            x86::Inst::kIdFucomip,
            x86::Inst::kIdFstp,
            x86::Inst::kIdFld,
            x86::Inst::kIdFstp,
            x86::Inst::kIdFld,
            x86::Inst::kIdFst,
            x86::Inst::kIdFstp,
            x86::Inst::kIdFfree,
            x86::Inst::kIdFld,
            x86::Inst::kIdFild,
            x86::Inst::kIdNone,
            x86::Inst::kIdFxch,
            x86::Inst::kIdFadd,
            x86::Inst::kIdFsub,
            x86::Inst::kIdFsubr,
            x86::Inst::kIdFmul,
            x86::Inst::kIdFdiv,
            x86::Inst::kIdFdivr,
            x86::Inst::kIdFadd,
            x86::Inst::kIdFsub,
            x86::Inst::kIdFsubr,
            x86::Inst::kIdFmul,
            x86::Inst::kIdFdiv,
            x86::Inst::kIdFdivr,
            x86::Inst::kIdFiadd,
            x86::Inst::kIdFisub,
            x86::Inst::kIdFisubr,
            x86::Inst::kIdFimul,
            x86::Inst::kIdFidiv,
            x86::Inst::kIdFidivr,
            x86::Inst::kIdFchs,
            x86::Inst::kIdFabs,
            x86::Inst::kIdFsqrt,
            x86::Inst::kIdFrndint,
            x86::Inst::kIdFscale,
            x86::Inst::kIdFsin,
            x86::Inst::kIdFcos,
            x86::Inst::kIdF2xm1,
            x86::Inst::kIdFptan,
            x86::Inst::kIdFsincos,
            x86::Inst::kIdFyl2x,
            x86::Inst::kIdFyl2xp1,
            x86::Inst::kIdFpatan,
            x86::Inst::kIdFucomi,
            x86::Inst::kIdFcom,
            x86::Inst::kIdFicom,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdFst,
            x86::Inst::kIdFist,
            x86::Inst::kIdFistp,
            x86::Inst::kIdFisttp,
            x86::Inst::kIdFnstsw,
            x86::Inst::kIdNone,
            x86::Inst::kIdInc,
            x86::Inst::kIdDec,
            x86::Inst::kIdLea,
            x86::Inst::kIdLea,
            x86::Inst::kIdLea,
            x86::Inst::kIdLea,
            x86::Inst::kIdShl,
            x86::Inst::kIdShr,
            x86::Inst::kIdSar,
            x86::Inst::kIdRol,
            x86::Inst::kIdRor,
            x86::Inst::kIdBt,
            x86::Inst::kIdBt,
            x86::Inst::kIdDiv,
            x86::Inst::kIdIdiv,
            x86::Inst::kIdCdq,
            x86::Inst::kIdShl,
            x86::Inst::kIdShr,
            x86::Inst::kIdSar,
            x86::Inst::kIdRol,
            x86::Inst::kIdRor,
            x86::Inst::kIdImul,
            x86::Inst::kIdShl,
            x86::Inst::kIdShr,
            x86::Inst::kIdSar,
            x86::Inst::kIdSbb,
            x86::Inst::kIdBtr,
            x86::Inst::kIdBts,
            x86::Inst::kIdBtc,
            x86::Inst::kIdStos,
            x86::Inst::kIdMovs,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone,
            x86::Inst::kIdNone
        };

        // Whether an instruction is of the guest's entries: its operand that is the
        // host's stack as one has no encoding, an immediate of it numbers a register
        // of the stack from the top, and memory is what it exchanges with the top.
        constexpr std::array<bool, CodeCount> makeEntryTable() noexcept
        {
            std::array<bool, CodeCount> table{};
            for (std::size_t code = codeOf(Code::CopyEntry); code <= codeOf(Code::StoreEntryStatusToMemory); code++)
            {
                table[code] = true;
            }
            return table;
        }

        constexpr auto EntryTable = makeEntryTable();

        // Of those, the ones whose encoding names the top where the instruction names
        // nothing else: the top popped into itself.
        constexpr std::array<bool, CodeCount> makeTopNamedTable() noexcept
        {
            std::array<bool, CodeCount> table{};
            table[codeOf(Code::DropEntry)] = true;
            return table;
        }

        constexpr auto TopNamedTable = makeTopNamedTable();

        // asmjit's instruction for a conditional one of Code's, of each condition: none of
        // the others has one here. Condition is numbered as asmjit's are, amd64's own way.
        using Conditioned = InstId (*)(x86::CondCode);

        constexpr std::array<Conditioned, CodeCount> makeConditionedTable() noexcept
        {
            std::array<Conditioned, CodeCount> table{};
            table[codeOf(Code::Set)] = &x86::Inst::setcc_from_cond;
            table[codeOf(Code::MoveIf)] = &x86::Inst::cmovcc_from_cond;
            table[codeOf(Code::JumpIf)] = &x86::Inst::jcc_from_cond;
            return table;
        }

        constexpr auto ConditionedTable = makeConditionedTable();

        static_assert(static_cast<std::uint8_t>(x86::CondCode::kO) == conditionOf(Condition::Overflow));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kB) == conditionOf(Condition::Below));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kNE) == conditionOf(Condition::NotEqual));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kA) == conditionOf(Condition::Above));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kNS) == conditionOf(Condition::NotSign));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kP) == conditionOf(Condition::Parity));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kL) == conditionOf(Condition::Less));
        static_assert(static_cast<std::uint8_t>(x86::CondCode::kG) == conditionOf(Condition::Greater));

        // The general register number as width bits of it: 8, 16, 32 or 64.
        x86::Gp general(std::uint8_t number, std::uint8_t width)
        {
            // By the width's power of two, from 8.
            constexpr std::array<x86::Gp (*)(std::uint32_t) noexcept, 4> WidthTable = { &x86::Gp::make_r8, &x86::Gp::make_r16, &x86::Gp::make_r32, &x86::Gp::make_r64 };
            return WidthTable[static_cast<std::size_t>(std::countr_zero(width)) - 3](number);
        }

        x86::Mem contextField(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(x86::gpq(Context.Number), static_cast<std::int32_t>(offset), size);
        }

        x86::Mem frameField(std::size_t offset)
        {
            return x86::qword_ptr(x86::rsp, FrameOffset + static_cast<std::int32_t>(offset));
        }

        // What an encoder keeps of a block, kept from translation to translation, so that
        // one allocates nothing once the thread has encoded a block as large; see
        // Encoder's members of the same names.
        struct EncoderScratch
        {
            std::vector<Label> Labels;
            std::vector<bool> Named;
            std::vector<std::uint32_t> Landings;
            std::vector<std::uint32_t> Exits;
            std::vector<std::pair<std::uint32_t, std::function<void()>>> Cold;
            std::vector<std::uint32_t> Starts;
            std::vector<std::uint32_t> Ends;
            std::vector<std::uint32_t> OffWayBytes;
        };

        class Encoder
        {
        public:
            // final: whether the block is the translation's last segment, whose cold code
            // follows its hot code, see encode.
            Encoder(x86::Assembler& assembler, const Lowering& lowering, const EncoderEnvironment& environment, Encoding& out, std::size_t origin, bool final, EncoderScratch& scratch) :
                m_Assembler(assembler),
                m_Lowering(lowering),
                m_Environment(environment),
                m_Out(out),
                m_Start(origin),
                m_Leave(assembler.new_label()),
                m_Labels(scratch.Labels),
                m_Named(scratch.Named),
                m_Landings(scratch.Landings),
                m_Exits(scratch.Exits),
                m_Final(final),
                m_Cold(scratch.Cold),
                m_Starts(scratch.Starts),
                m_Ends(scratch.Ends),
                m_OffWayBytes(scratch.OffWayBytes)
            {
                m_Labels.clear();
                for (std::uint32_t label = 0; label < lowering.Code.LabelCount; label++)
                {
                    m_Labels.push_back(assembler.new_label());
                }
                m_Named.assign(lowering.Code.LabelCount, false);
                m_Landings.clear();
                m_Exits.assign(lowering.Code.LabelCount, 0);
                m_Cold.clear();
                m_Framed = !environment.Frames || lowering.SlotCount != 0 || std::ranges::any_of(lowering.Code.Instructions, [](const Instruction& instruction)
                {
                    return instruction.Kind == InstructionKind::Call || (instruction.Kind == InstructionKind::Exit && instruction.Exit == ExitCode::Recorded);
                });
                // The block's own exit to where the next segment's code is: its last, as
                // landings follow the block's exits and are none of them.
                if (environment.Continuation)
                {
                    const std::vector<Instruction>& instructions = lowering.Code.Instructions;
                    for (std::size_t index = 0; index < instructions.size(); index++)
                    {
                        const Instruction& instruction = instructions[index];
                        if (instruction.Kind != InstructionKind::Exit || instruction.Condition != ExitCondition::Always)
                        {
                            continue;
                        }
                        const bool called = (instruction.Exit == ExitCode::Call || instruction.Exit == ExitCode::CallIndirect) && instruction.Returns == *environment.Continuation;
                        const bool jumped = instruction.Exit == ExitCode::Linked && instruction.Detail == *environment.Continuation;
                        if (called || jumped)
                        {
                            m_Continuing = index;
                        }
                    }
                }
                if (environment.Offsets)
                {
                    m_Starts.assign(lowering.Code.Instructions.size(), 0);
                    m_Ends.assign(lowering.Code.Instructions.size(), 0);
                    m_OffWayBytes.assign(lowering.Code.Instructions.size(), 0);
                }
            }

            // Whether the block goes on at the next segment's code, which follows its own.
            bool continues() const noexcept
            {
                return m_Continuing != NoContinuing;
            }

            // The block's code up to its exit to the next segment's, which falls into
            // that, or all of it: the frame, and the instructions in order.
            std::optional<Failure> hot()
            {
                m_AccessesFrom = m_Out.Accesses.size();
                const std::uint32_t start = offset();
                frame();
                std::optional<Failure> failure = encodeInstructions(0, continues() ? m_Continuing + 1 : m_Lowering.Code.Instructions.size());
                unframed(start);
                return failure;
            }

            // Code of a block without a frame, from start on, which keeps nothing on the
            // host's stack: where its push or its call's return frame finds the stack run
            // out, the return frames are dropped and the write made again, as at a frame's
            // probe.
            void unframed(std::uint32_t start)
            {
                if (!m_Framed && offset() > start)
                {
                    m_Out.Probes.push_back({ start, offset(), 0 });
                }
            }

            // After every segment's hot code: what the block's exits keep off the way the
            // code goes on, the instructions after the exit to the next segment's, and the
            // code that leaves as recorded.
            std::optional<Failure> cold()
            {
                const std::vector<Instruction>& instructions = m_Lowering.Code.Instructions;
                const std::uint32_t coldStart = offset();
                for (const auto& [index, deferred] : m_Cold)
                {
                    const std::uint32_t start = offset();
                    deferred();
                    if (m_Environment.Offsets)
                    {
                        m_OffWayBytes[index] += offset() - start;
                    }
                }
                if (continues())
                {
                    if (std::optional<Failure> failure = encodeInstructions(m_Continuing + 1, instructions.size()))
                    {
                        return failure;
                    }
                }
                // Where its exits as recorded go, if it has any: the last falls into it.
                if (m_Records)
                {
                    const std::uint32_t leaving = offset();
                    leave();
                    if (m_Environment.Offsets)
                    {
                        m_Out.LeaveBytes += offset() - leaving;
                    }
                }
                unframed(coldStart);
                return std::nullopt;
            }

            // After every segment's cold code, in the segments' order: the instructions'
            // offsets, and the landings'.
            std::optional<Failure> finish()
            {
                if (m_Environment.Offsets)
                {
                    m_Out.Offsets.insert(m_Out.Offsets.end(), m_Starts.begin(), m_Starts.end());
                    m_Out.Ends.insert(m_Out.Ends.end(), m_Ends.begin(), m_Ends.end());
                    m_Out.OffWayBytes.insert(m_Out.OffWayBytes.end(), m_OffWayBytes.begin(), m_OffWayBytes.end());
                }
                // The labels that instructions named are bound by now.
                for (std::uint32_t label = 0; label < m_Labels.size(); label++)
                {
                    if (m_Named[label] && !m_Assembler.code()->is_label_bound(m_Labels[label]))
                    {
                        return Failure{ .Stage = "encoder", .Operation = NoOperation, .Form = {}, .Reason = std::format("L{} is not bound", label) };
                    }
                }
                // Each access's landing, as its offset.
                for (std::size_t i = 0; i < m_Landings.size(); i++)
                {
                    const std::uint32_t exit = m_Exits[m_Landings[i]];
                    m_Out.Accesses[m_AccessesFrom + i].Landing = exit != 0 ? exit : static_cast<std::uint32_t>(m_Assembler.code()->label_offset(m_Labels[m_Landings[i]]) - m_Start);
                }
                return std::nullopt;
            }

        private:
            static constexpr std::size_t NoContinuing = SIZE_MAX;

            // The instructions from first up to end, in order, each where the one before
            // it ends.
            std::optional<Failure> encodeInstructions(std::size_t first, std::size_t end)
            {
                const Block& block = m_Lowering.Code;
                for (std::size_t index = first; index < end; index++)
                {
                    const Instruction& instruction = block.Instructions[index];
                    m_Last = index + 1 == block.Instructions.size();
                    const std::uint32_t start = offset();
                    if (m_Environment.Popped && index + 1 < end)
                    {
                        const std::optional<bool> fused = popped(instruction, block.Instructions[index + 1]);
                        if (!fused)
                        {
                            return Failure{ .Stage = "encoder", .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: no popping encoding", index) };
                        }
                        if (*fused)
                        {
                            record(index, start);
                            index++;
                            record(index, offset());
                            continue;
                        }
                    }
                    m_Before = index == 0 ? nullptr : &block.Instructions[index - 1];
                    m_Index = index;
                    if (Problem problem = (this->*KindTable[static_cast<std::size_t>(instruction.Kind)])(instruction))
                    {
                        return Failure{ .Stage = "encoder", .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: {}", index, *problem) };
                    }
                    record(index, start);
                }
                return std::nullopt;
            }

            // Where the instruction's code starts and ends, where they are asked for.
            void record(std::size_t index, std::uint32_t start)
            {
                if (m_Environment.Offsets)
                {
                    m_Starts[index] = start;
                    m_Ends[index] = offset();
                }
            }

            std::uint32_t offset() const
            {
                return static_cast<std::uint32_t>(m_Assembler.offset() - m_Start);
            }

            Problem storeGeneral(HostRegister reg, const x86::Mem& memory, std::uint8_t size)
            {
                if (size != 4 && size != 8)
                {
                    return std::format("a general register is not {} bytes", size);
                }
                // ESP's home holds it as a pointer, with the guest's base where there is
                // one: the value is its low half, and a register's other half is zero.
                if (reg == StackPointer && m_Environment.Based && size == 8)
                {
                    x86::Mem high = memory;
                    high.add_offset(4);
                    high.set_size(4);
                    x86::Mem low = memory;
                    low.set_size(4);
                    m_Assembler.mov(low, x86::gpd(reg.Number));
                    m_Assembler.mov(high, 0);
                    return std::nullopt;
                }
                m_Assembler.mov(memory, size == 8 ? x86::gpq(reg.Number) : x86::gpd(reg.Number));
                return std::nullopt;
            }

            Problem loadGeneral(HostRegister reg, const x86::Mem& memory, std::uint8_t size)
            {
                if (size != 4 && size != 8)
                {
                    return std::format("a general register is not {} bytes", size);
                }
                m_Assembler.mov(size == 8 ? x86::gpq(reg.Number) : x86::gpd(reg.Number), memory);
                // ESP's home holds it as a pointer: with the guest's base, where there is one.
                if (reg == StackPointer && m_Environment.Based)
                {
                    m_Assembler.lea(x86::gpq(StackPointer.Number), x86::ptr(x86::gpq(StackPointer.Number), x86::gpq(Base.Number)));
                }
                return std::nullopt;
            }

            // All 16 bytes, or a home's 8 of an f64 or 4 of an f32, the register's low bits.
            static InstId vectorMoveOf(std::uint8_t size)
            {
                switch (size)
                {
                case 4:
                    return x86::Inst::kIdMovss;
                case 8:
                    return x86::Inst::kIdMovsd;
                default:
                    return x86::Inst::kIdMovups;
                }
            }

            Problem storeVector(HostRegister reg, const x86::Mem& memory, std::uint8_t size)
            {
                m_Assembler.emit(vectorMoveOf(size), memory, x86::xmm(reg.Number));
                return std::nullopt;
            }

            Problem loadVector(HostRegister reg, const x86::Mem& memory, std::uint8_t size)
            {
                m_Assembler.emit(vectorMoveOf(size), x86::xmm(reg.Number), memory);
                return std::nullopt;
            }

            Problem storeVectorControl(HostRegister, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.stmxcsr(memory);
                return std::nullopt;
            }

            Problem loadVectorControl(HostRegister, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.ldmxcsr(memory);
                return std::nullopt;
            }

            Problem storeFloatControl(HostRegister, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.fnstcw(memory);
                return std::nullopt;
            }

            Problem loadFloatControl(HostRegister, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.fldcw(memory);
                return std::nullopt;
            }

            using CopyEncoder = Problem (Encoder::*)(HostRegister, const x86::Mem&, std::uint8_t);

            // A register's copy to memory and from it, in RegisterClass's order. An x87
            // register has none: Stacking will place those. Nor have the flags, which are
            // no part's home: the guest's are in the context; nor the host's x87 stack,
            // which is none.
            static constexpr std::array<CopyEncoder, RegisterClassCount> StoreTable = { &Encoder::storeGeneral, &Encoder::storeVector, nullptr, nullptr, &Encoder::storeVectorControl, &Encoder::storeFloatControl, nullptr };
            static constexpr std::array<CopyEncoder, RegisterClassCount> LoadTable = { &Encoder::loadGeneral, &Encoder::loadVector, nullptr, nullptr, &Encoder::loadVectorControl, &Encoder::loadFloatControl, nullptr };

            // The bytes of a spill slot that a register of each class is, in RegisterClass's
            // order: a cell's Low, or the whole cell. None where the class has no slot.
            static constexpr std::array<std::uint8_t, RegisterClassCount> SlotSizeTable = { 8, 16, 0, 0, 0, 0, 0 };

            // Where a copy's operand that is not its register is, of a register of reg's
            // class: memory as it says, or a spill slot's cell in the frame.
            Problem placeOf(const Operand& operand, HostRegister reg, x86::Mem& memory)
            {
                if (operand.Kind == OperandKind::Slot)
                {
                    const std::uint8_t size = SlotSizeTable[static_cast<std::size_t>(reg.Class)];
                    if (size == 0)
                    {
                        return "a register of this class has no spill slot";
                    }
                    if (operand.Slot >= m_Lowering.SlotCount)
                    {
                        return std::format("s{} is not in the frame", operand.Slot);
                    }
                    memory = x86::ptr(x86::rsp, CellsOffset + CellSize * static_cast<std::int32_t>(operand.Slot), size);
                    return std::nullopt;
                }
                if (operand.Memory.Base.Virtual || operand.Memory.Base.Host.Class != RegisterClass::General)
                {
                    return "memory is not addressed by a general register of the host's";
                }
                memory = x86::ptr(x86::gpq(operand.Memory.Base.Host.Number), operand.Memory.Displacement, operand.Memory.Size);
                return std::nullopt;
            }

            // A general register's 64 bits, but ESP's home's with based addressing, which
            // holds a pointer: what is copied from it is its low half, the value, and what
            // is copied to it has the guest's base added. MOV and LEA leave the flags.
            Problem moveGeneral(HostRegister to, HostRegister from, std::uint8_t width)
            {
                if (m_Environment.Based && to == StackPointer)
                {
                    m_Assembler.lea(x86::gpq(to.Number), x86::ptr(x86::gpq(from.Number), x86::gpq(Base.Number)));
                    return std::nullopt;
                }
                if (m_Environment.Based && from == StackPointer)
                {
                    m_Assembler.mov(x86::gpd(to.Number), x86::gpd(from.Number));
                    return std::nullopt;
                }
                if (width != 0 && width <= NarrowestRegisterWrite)
                {
                    m_Assembler.mov(x86::gpd(to.Number), x86::gpd(from.Number));
                    return std::nullopt;
                }
                m_Assembler.mov(x86::gpq(to.Number), x86::gpq(from.Number));
                return std::nullopt;
            }

            Problem moveVector(HostRegister to, HostRegister from, std::uint8_t)
            {
                m_Assembler.movaps(x86::xmm(to.Number), x86::xmm(from.Number));
                return std::nullopt;
            }

            // A copy between two registers of one class, in RegisterClass's order: the
            // classes with more than one register that a copy is between.
            Problem move(HostRegister to, HostRegister from, std::uint8_t width)
            {
                using MoveEncoder = Problem (Encoder::*)(HostRegister, HostRegister, std::uint8_t);
                static constexpr std::array<MoveEncoder, RegisterClassCount> MoveTable = { &Encoder::moveGeneral, &Encoder::moveVector, nullptr, nullptr, nullptr, nullptr, nullptr };
                const MoveEncoder encoder = to.Class == from.Class ? MoveTable[static_cast<std::size_t>(to.Class)] : nullptr;
                if (encoder == nullptr)
                {
                    return "a copy between these registers has no encoding";
                }
                if (to == from)
                {
                    return std::nullopt;
                }
                return (this->*encoder)(to, from, width);
            }

            Problem copy(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                const auto placed = [](const Operand& operand)
                {
                    return operand.Kind == OperandKind::Memory || operand.Kind == OperandKind::Slot;
                };
                if (to.Kind == OperandKind::Host && from.Kind == OperandKind::Host)
                {
                    return move(to.Host, from.Host, instruction.Width);
                }
                const bool store = placed(to) && from.Kind == OperandKind::Host;
                const bool load = to.Kind == OperandKind::Host && placed(from);
                if (!store && !load)
                {
                    return "a copy that is not between a host register and a register, memory or a spill slot has no encoding";
                }
                const HostRegister reg = store ? from.Host : to.Host;
                const CopyEncoder encoder = (store ? StoreTable : LoadTable)[static_cast<std::size_t>(reg.Class)];
                if (encoder == nullptr)
                {
                    return "a register of this class has no copy";
                }
                x86::Mem memory;
                if (Problem problem = placeOf(store ? to : from, reg, memory))
                {
                    return problem;
                }
                return (this->*encoder)(reg, memory, static_cast<std::uint8_t>(memory.size()));
            }

            Problem marker(const Instruction& instruction)
            {
                const Marker& marker = m_Lowering.Code.Markers[instruction.Detail];
                m_Out.Instructions.emplace_back(offset(), marker.At);
                if (marker.Stored || marker.Hooked || marker.Watched)
                {
                    m_Assembler.mov(contextField(offsetof(ThreadContext, EIP), 4), marker.At);
                }
                if (marker.Hooked)
                {
                    // To the hook stub, with where to come back: as in the direct
                    // translator's code, which leaves the flags alone too.
                    Label resume = m_Assembler.new_label();
                    m_Assembler.mov(contextField(offsetof(ThreadContext, HookNext), 4), marker.Next);
                    m_Assembler.lea(Scratch, x86::ptr(resume));
                    m_Assembler.mov(contextField(offsetof(ThreadContext, HookResume), 8), Scratch);
                    m_Assembler.jmp(imm(m_Environment.HookStub));
                    m_Assembler.bind(resume);
                }
                if (marker.Watched)
                {
                    // What is written over a patch point finds the guest's flags in the
                    // host's, see Recompiler::watchInstruction, and may change them: the
                    // one place lowered code has them there, loaded from the context and
                    // stored back. The host's direction flag is clear after, as it was.
                    const x86::Mem flags = contextField(offsetof(ThreadContext, EFLAGS), 8);
                    m_Assembler.push(flags);
                    m_Assembler.popfq();
                    m_Out.PatchPoints.emplace_back(offset(), marker.At);
                    m_Assembler.embed(PatchPoint, sizeof(PatchPoint));
                    m_Assembler.pushfq();
                    m_Assembler.pop(flags);
                    m_Assembler.cld();
                }
                return std::nullopt;
            }

            // The frame's bytes: what a block is entered off a 16-byte boundary by, and whole
            // cells, the spill slots' and a spare one. None where nothing is put in it:
            // no slot, no handler's call, no exit as recorded, whose record is in it; the
            // block calls no host code then that needs the stack aligned.
            std::int32_t frameSize() const
            {
                if (!m_Framed)
                {
                    return 0;
                }
                return aligned(static_cast<std::size_t>(CellsOffset) + static_cast<std::size_t>(CellSize) * (m_Lowering.SlotCount + 1));
            }

            // Makes the frame, where the block starts: every way through the block has it
            // then, whichever label it comes by, and so has the code that leaves, whose
            // record is in it. It leaves the flags, which the block has as it was entered
            // with them: MOV and LEA do. A block is entered as its caller's call or jump
            // left RSP, on a 16-byte boundary or 8 bytes below one, as the direct
            // translator's code is: what calls the host's code aligns it there, see
            // callAligned. The frame's pages are read on the way down, its last byte the
            // last, so that the host's stack runs out at a read, as the block is entered,
            // where nothing is lost, see StackProbe; and what the block's code puts below
            // it: a host call's alignment, two copies of RSP and its return address, or a
            // push. A block without one keeps nothing on the host's stack: its code is a
            // probe whole, see unframed.
            void frame()
            {
                constexpr std::int32_t BelowFrame = 32;
                const std::int32_t size = frameSize();
                if (size == 0)
                {
                    return;
                }
                const std::int32_t reach = size + BelowFrame;
                const std::uint32_t probing = offset();
                for (std::int32_t page = PageSize; page < reach; page += PageSize)
                {
                    m_Assembler.mov(Scratch.r8(), x86::byte_ptr(x86::rsp, -page));
                }
                m_Assembler.mov(Scratch.r8(), x86::byte_ptr(x86::rsp, -reach));
                m_Out.Probes.push_back({ probing, offset(), 0 });
                if (m_Environment.Offsets)
                {
                    m_Out.FrameBytes += offset() - probing;
                }
                const std::uint32_t lowered = offset();
                m_Assembler.lea(x86::rsp, x86::ptr(x86::rsp, -size));
                if (m_Environment.Offsets)
                {
                    m_Out.FrameBytes += offset() - lowered;
                }
                // What the handlers find their operands, the guest's state and the
                // block's exit by: nothing reads it in a block that calls none.
                if (std::ranges::none_of(m_Lowering.Code.Instructions, [](const Instruction& instruction)
                {
                    return instruction.Kind == InstructionKind::Call;
                }))
                {
                    return;
                }
                m_Assembler.lea(Scratch, x86::ptr(x86::rsp, CellsOffset));
                m_Assembler.mov(frameField(offsetof(bil::Frame, Values)), Scratch);
                m_Assembler.mov(frameField(offsetof(bil::Frame, State)), x86::gpq(Context.Number));
                m_Assembler.lea(Scratch, x86::ptr(x86::rsp, ExitOffset));
                m_Assembler.mov(frameField(offsetof(bil::Frame, Exit)), Scratch);
                m_Assembler.mov(frameField(offsetof(bil::Frame, Current)), 0);
                m_Assembler.mov(frameField(offsetof(bil::Frame, Journal)), 0);
                m_Assembler.mov(frameField(offsetof(bil::Frame, StatusUndefined)), 0);
                m_Assembler.mov(frameField(offsetof(bil::Frame, Unspecified)), 0);
            }

            using KindEncoder = Problem (Encoder::*)(const Instruction&);

            // A call of the host's function in Scratch, with RSP on a 16-byte boundary, as
            // the host's convention has it, whichever of the two the block was entered
            // at: kept in R11, which the call changes, twice under the boundary, and
            // taken back after. AND changes the flags, which the call does too.
            void callAligned()
            {
                m_Assembler.mov(x86::r11, x86::rsp);
                m_Assembler.and_(x86::rsp, -FrameAlignment);
                m_Assembler.push(x86::r11);
                m_Assembler.push(x86::r11);
                bjit::amd64::callHost(m_Assembler, Scratch);
                m_Assembler.mov(x86::rsp, x86::qword_ptr(x86::rsp));
            }

            Problem call(const Instruction& instruction)
            {
                const GenericCall& generic = m_Lowering.Code.Calls[instruction.Detail];
                // An operation without a result has the spare cell as its own, which no
                // handler writes and nothing reads.
                bil::Instruction& operation = m_Out.Operations.emplace_back(bil::Instruction{ .Run = generic.Run, .Result = m_Lowering.SlotCount, .Operands = {}, .Immediate = generic.Immediate, .Auxiliary = generic.Auxiliary, .Source = generic.Source });
                std::uint32_t read = 0;
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind != OperandKind::Slot || operand.Slot >= m_Lowering.SlotCount)
                    {
                        return std::format("a call's operand {} is no spill slot of the frame", i);
                    }
                    if (operand.Access == Access::Write)
                    {
                        operation.Result = operand.Slot;
                    }
                    else if (read == operation.Operands.size())
                    {
                        return "a call reads more operands than an operation has";
                    }
                    else
                    {
                        operation.Operands[read++] = operand.Slot;
                    }
                }
                m_Assembler.mov(bjit::amd64::hostArgument(0), reinterpret_cast<std::uint64_t>(&operation));
                m_Assembler.lea(bjit::amd64::hostArgument(1), x86::ptr(x86::rsp, FrameOffset));
                m_Assembler.mov(Scratch, reinterpret_cast<std::uint64_t>(generic.Run));
                callAligned();
                // The handler changes the marks' map's register, which the block keeps.
                if (const std::optional<HostRegister> map = amd64::host(m_Environment.Based).MarkMap)
                {
                    m_Assembler.mov(x86::gpq(map->Number), static_cast<std::uint64_t>(WriteWatch::marks()));
                }
                return std::nullopt;
            }

            Problem exitRecorded(const Instruction& instruction)
            {
                m_Records = true;
                if (instruction.Condition == ExitCondition::Ended)
                {
                    m_Assembler.test(Returned, Returned);
                    m_Assembler.jz(m_Leave);
                }
                // The last segment's last instruction falls into the code that leaves, which
                // follows it.
                else if (!m_Last || !m_Final)
                {
                    m_Assembler.jmp(m_Leave);
                }
                return std::nullopt;
            }

            // The stubs' leave, which drops the frame: the one that stores the status flags
            // from the host's first, where the exit left them there.
            Problem jumpToLeave(const Instruction& instruction)
            {
                void* const stub = instruction.StatusLeft ? m_Environment.LeaveStatusStub : m_Environment.LeaveStub;
                if (stub == nullptr)
                {
                    return "the stubs have no leave that stores the status flags";
                }
                m_Assembler.jmp(imm(stub));
                return std::nullopt;
            }

            // The stop is the thread's already.
            Problem exitStopped(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit with the stop the thread's is not always taken";
                }
                return jumpToLeave(instruction);
            }

            // The frame is dropped, by an LEA, which leaves the flags the boundary's copies
            // loaded: the next block makes its own from where this one was entered. Then
            // the jump the dispatcher links, as the direct translator's: E9 and a
            // displacement, aligned so that one store replaces it, which leads to the code
            // right after it until it is linked. That code leaves for the dispatcher with
            // where the jump is, by the exit stub, which stores the homes: they hold what
            // the context has. The status flags, which the host's hold at the exit, it
            // stores first, the context's other bits of EFLAGS kept.
            Problem exitLinked(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit by a linked jump is not always taken";
                }
                dropFrame();
                // To the next segment's code, which follows.
                if (m_Index == m_Continuing)
                {
                    return std::nullopt;
                }
                linkedJump(instruction.Detail);
                return std::nullopt;
            }

            // Drops the frame, by an LEA, which leaves the flags; nothing where there is none.
            void dropFrame()
            {
                if (frameSize() != 0)
                {
                    m_Assembler.lea(x86::rsp, x86::ptr(x86::rsp, frameSize()));
                }
            }

            // Where the dispatcher may link: the rel32 of the next instruction, of an opcode
            // byte, aligned so that one store replaces it.
            void alignLinkable()
            {
                while ((m_Assembler.offset() + 1) % LinkAlignment != 0)
                {
                    m_Assembler.embed_uint8(NoOperationByte);
                }
            }

            // Leaves for the dispatcher by the exit stub, to address, with where the jump
            // or the call the dispatcher links is: the status flags, which the host's hold,
            // stored first, the context's other bits of EFLAGS kept, by the stub's entry
            // that does, where it has one. Only until the exit is linked: then the jump goes
            // to the next block, the flags still in the host's.
            void leaveToLink(Address address, const Label& site)
            {
                const bool stubStores = m_Status && m_Environment.ExitStatusStub != nullptr;
                if (m_Status && !stubStores)
                {
                    m_Assembler.pushfq();
                    m_Assembler.pop(Scratch);
                    m_Assembler.and_(Scratch.r32(), bil::StatusMask);
                    m_Assembler.and_(contextField(offsetof(ThreadContext, EFLAGS), 4), static_cast<std::int32_t>(~bil::StatusMask));
                    m_Assembler.or_(contextField(offsetof(ThreadContext, EFLAGS), 4), Scratch.r32());
                }
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP), 4), address);
                m_Assembler.lea(Scratch, x86::ptr(site));
                m_Assembler.mov(contextField(offsetof(ThreadContext, ExitLink), 8), Scratch);
                m_Assembler.jmp(imm(stubStores ? m_Environment.ExitStatusStub : m_Environment.ExitStub));
            }

            // The jump the dispatcher links, with the frame dropped: E9 and a displacement
            // that leads to the code right after it, which leaves for the dispatcher, until
            // it is linked.
            void linkedJump(Address address)
            {
                alignLinkable();
                const Label jump = m_Assembler.new_label();
                m_Assembler.bind(jump);
                m_Assembler.embed_uint8(JumpByte);
                m_Assembler.embed_uint32(0);
                leaveToLink(address, jump);
            }

            // The guest address in R14 looked up in the table of the blocks' indirect
            // entries, and gone to by a jump, or by a call. The look-up takes R11 and R13,
            // which no edge has guest state in. MOV and MOVZX leave the flags.
            void lookUp(bool called)
            {
                m_Assembler.mov(x86::r11, contextField(offsetof(ThreadContext, IndirectTable), 8));
                static_assert(BlockLinker::IndirectIndexBits == 16);
                m_Assembler.movzx(x86::r13d, x86::gpw(ExitTarget.Number));
                if (called)
                {
                    m_Assembler.call(x86::qword_ptr(x86::r11, x86::r13, 3));
                    return;
                }
                m_Assembler.jmp(x86::qword_ptr(x86::r11, x86::r13, 3));
            }

            // Code that goes after every segment's own, where the block goes on at the next
            // one's: else here, made no function of its own.
            template <typename Code>
            void offWay(Code&& code)
            {
                if (continues())
                {
                    m_Cold.emplace_back(static_cast<std::uint32_t>(m_Index), std::function<void()>(std::forward<Code>(code)));
                    return;
                }
                code();
            }

            // Where a call's return comes back, with the guest address it returns to in R14D
            // and the guest's state as at a linked exit, the status flags in the host's: on
            // into the next segment's code where the call is the block's exit to it, or to
            // the block at returns by a linked jump, where it is that address; else to the
            // address as an exit to a computed address goes. Where the flags are dead
            // there, CMP R14D, imm32 checks it; else the check borrows RCX, kept in R13,
            // and leaves the flags: LEA ECX, [R14 + disp32] is zero where R14D is returns,
            // and JRCXZ tests it. The immediate or the displacement, aligned so that one
            // store replaces it, is told in ReturnChecks with what retires it: an address
            // no guest code lies at, as the direct translator's code has it.
            void returnCheck(Address returns)
            {
                // The value's offset in its instruction, after REX, opcode and ModRM.
                constexpr std::size_t ValueOffset = 3;
                constexpr std::uint32_t Nowhere = 0xFFFFFFFF;
                const auto pad = [&]
                {
                    while ((m_Assembler.offset() + ValueOffset) % 4 != 0)
                    {
                        m_Assembler.embed_uint8(NoOperationByte);
                    }
                };
                const bool continuing = m_Index == m_Continuing;
                const Label miss = m_Assembler.new_label();
                if (m_Environment.ReturnFlagsDead)
                {
                    pad();
                    m_Out.ReturnChecks.push_back({ static_cast<std::uint32_t>(offset() + ValueOffset), Nowhere });
                    static constexpr std::uint8_t Cmp[] = { 0x41, 0x81, 0xFE };
                    m_Assembler.embed(Cmp, sizeof(Cmp));
                    m_Assembler.embed_uint32(returns);
                    m_Assembler.jne(miss);
                    if (!continuing)
                    {
                        linkedJump(returns);
                    }
                    offWay([this, miss]
                    {
                        m_Assembler.bind(miss);
                        lookUp(false);
                    });
                    return;
                }
                m_Assembler.mov(x86::r13, x86::rcx);
                pad();
                m_Out.ReturnChecks.push_back({ static_cast<std::uint32_t>(offset() + ValueOffset), 0u - Nowhere });
                static constexpr std::uint8_t Lea[] = { 0x41, 0x8D, 0x8E };
                m_Assembler.embed(Lea, sizeof(Lea));
                m_Assembler.embed_uint32(0u - returns);
                const Label hit = m_Assembler.new_label();
                m_Assembler.short_().jecxz(x86::ecx, hit);
                m_Assembler.jmp(miss);
                m_Assembler.bind(hit);
                m_Assembler.mov(x86::rcx, x86::r13);
                if (!continuing)
                {
                    linkedJump(returns);
                }
                offWay([this, miss]
                {
                    m_Assembler.bind(miss);
                    m_Assembler.mov(x86::rcx, x86::r13);
                    lookUp(false);
                });
            }

            // A call the dispatcher links, as a linked exit's jump: E8 and a displacement,
            // aligned, to code off the way that leaves for the dispatcher with the call's
            // site until it is linked. The exit stub drops the return frame with the
            // others.
            Problem exitCall(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit by a call is not always taken";
                }
                dropFrame();
                alignLinkable();
                const Label site = m_Assembler.new_label();
                const Label unlinked = m_Assembler.new_label();
                m_Assembler.bind(site);
                m_Assembler.call(unlinked);
                returnCheck(instruction.Returns);
                offWay([this, site, unlinked, to = instruction.Detail]
                {
                    m_Assembler.bind(unlinked);
                    leaveToLink(to, site);
                });
                return std::nullopt;
            }

            // A call of what the table has for the guest address in R14, as an exit to a
            // computed address goes there.
            Problem exitCallIndirect(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit by a call to a computed address is not always taken";
                }
                dropFrame();
                lookUp(true);
                returnCheck(instruction.Returns);
                return std::nullopt;
            }

            // The host's return, with the guest address in R14: to the check of the call
            // that made the return frame, or to the stubs' sentinel. RET leaves the flags.
            Problem exitReturn(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit by a return is not always taken";
                }
                dropFrame();
                m_Assembler.ret();
                return std::nullopt;
            }

            // The frame is dropped as a linked exit drops it, and the guest address a copy
            // left in R14 is looked up as the direct translator's code looks one up: in
            // the table of the blocks' indirect entries, each of which checks that the
            // address is its block's, and leaves for the dispatcher by the stubs' miss
            // code where it is not, as the table's empty entries do. MOV, MOVZX, LEA and
            // JMP leave the flags.
            Problem exitIndirect(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit to a computed address is not always taken";
                }
                dropFrame();
                lookUp(false);
                return std::nullopt;
            }

            // A fault's landing by the stubs' exit: where it is all of its landing, no code,
            // the access's landing the stub itself; else a jump to it.
            Problem exitFaulted(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit by the stubs' exit is not always taken";
                }
                void* const stub = instruction.Detail != 0 ? m_Environment.ExitStatusStub : m_Environment.ExitStub;
                if (stub == nullptr)
                {
                    return "the stubs have no exit that stores the status flags";
                }
                if (m_Before != nullptr && m_Before->Kind == InstructionKind::Label && m_Before->Detail < m_Exits.size())
                {
                    m_Exits[m_Before->Detail] = instruction.Detail != 0 ? ExitStatusLanding : ExitLanding;
                    return std::nullopt;
                }
                m_Assembler.jmp(imm(stub));
                return std::nullopt;
            }

            // The guest's state is in the context, and so is the address it goes on at
            // from here: the stubs' leave drops the frame.
            Problem exitDispatched(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit through the dispatcher is not always taken";
                }
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP), 4), instruction.Detail);
                return jumpToLeave(instruction);
            }

            // The stop made the thread's, as leaveAsRecorded makes one a handler recorded.
            Problem exitStop(const Instruction& instruction)
            {
                if (instruction.Condition != ExitCondition::Always)
                {
                    return "an exit that stops the thread is not always taken";
                }
                if (instruction.Detail >= m_Lowering.Code.Stops.size())
                {
                    return std::format("stop {} is not in the block", instruction.Detail);
                }
                const StopRecord& record = m_Lowering.Code.Stops[instruction.Detail];
                static_assert(sizeof(ThreadContext::EIP) == 4 && sizeof(ThreadContext::Fault) == 4 && sizeof(ThreadContext::FaultAddress) == 4 && sizeof(ThreadContext::Stop) == 4);
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP), 4), record.Source);
                m_Assembler.mov(contextField(offsetof(ThreadContext, Fault), 4), static_cast<std::uint32_t>(record.Fault));
                m_Assembler.mov(contextField(offsetof(ThreadContext, FaultAddress), 4), 0);
                m_Assembler.mov(contextField(offsetof(ThreadContext, Stop), 4), static_cast<std::uint32_t>(record.Reason));
                return jumpToLeave(instruction);
            }

            Problem exit(const Instruction& instruction)
            {
                // In ExitCode's order.
                static constexpr std::array<KindEncoder, ExitCodeCount> ExitTable = { &Encoder::exitRecorded, &Encoder::exitStopped, &Encoder::exitLinked, &Encoder::exitIndirect, &Encoder::exitDispatched, &Encoder::exitStop, &Encoder::exitCall, &Encoder::exitCallIndirect, &Encoder::exitReturn, &Encoder::exitFaulted };
                return (this->*ExitTable[static_cast<std::size_t>(instruction.Exit)])(instruction);
            }

            Problem label(const Instruction& instruction)
            {
                if (instruction.Detail >= m_Labels.size() || m_Assembler.bind(m_Labels[instruction.Detail]) != asmjit::Error::kOk)
                {
                    return std::format("L{} cannot be bound", instruction.Detail);
                }
                return std::nullopt;
            }

            // Where the exits as recorded go: the record made the thread's, then the stubs'
            // leave, with the host's control values, as FloatControl has them at calls.
            void leave()
            {
                m_Assembler.bind(m_Leave);
                m_Assembler.mov(bjit::amd64::hostArgument(0), x86::gpq(Context.Number));
                m_Assembler.lea(bjit::amd64::hostArgument(1), x86::ptr(x86::rsp, ExitOffset));
                m_Assembler.mov(Scratch, reinterpret_cast<std::uint64_t>(&leaveAsRecorded));
                callAligned();
                m_Assembler.jmp(imm(m_Environment.LeaveStub));
            }

            Problem unplaced(const Operand&, std::uint8_t, asmjit::Operand&)
            {
                return "it is no register, memory or immediate";
            }

            Problem encodeRegister(const Operand& operand, std::uint8_t width, asmjit::Operand& out)
            {
                // A vector register is its 128 bits, whatever of them the instruction is of.
                if (operand.Host.Class == RegisterClass::Vector)
                {
                    out = x86::xmm(operand.Host.Number);
                    return std::nullopt;
                }
                if (operand.Host.Class != RegisterClass::General)
                {
                    return "its register is neither a general one nor a vector";
                }
                if (width != 8 && width != 16 && width != 32 && width != 64)
                {
                    return std::format("its register is of {} bits", width);
                }
                out = general(operand.Host.Number, width);
                return std::nullopt;
            }

            Problem encodeMemory(const Operand& operand, std::uint8_t width, asmjit::Operand& out)
            {
                const auto hosts = [](const AddressRegister& address)
                {
                    return !address.Virtual && address.Host.Class == RegisterClass::General;
                };
                if ((!operand.Memory.Absolute && !hosts(operand.Memory.Base)) || (operand.Memory.Adds && !hosts(operand.Memory.Added)))
                {
                    return "its memory is not addressed by a general register of the host's";
                }
                if (operand.Memory.Size * 8 != width)
                {
                    return std::format("its memory is {} bytes, not {} bits", operand.Memory.Size, width);
                }
                // The guest's memory below 2 GB at an address alone: its 32 bits, which the
                // processor sign-extends, the guest address zero-extended.
                if (operand.Memory.Guest && operand.Memory.Absolute)
                {
                    if (m_Environment.Based)
                    {
                        return "its guest memory is at an address alone, which based addressing has not";
                    }
                    x86::Mem absolute = x86::ptr(static_cast<std::uint64_t>(static_cast<std::uint32_t>(operand.Memory.Displacement)), operand.Memory.Size);
                    absolute.set_addr_abs();
                    out = absolute;
                    return std::nullopt;
                }
                const x86::Gp base = x86::gpq(operand.Memory.Base.Host.Number);
                // The guest's memory: its address is the register's 64 bits, a guest
                // address zero-extended, from the guest's base where there is one. Without
                // one, a scale, a register added or a displacement is the address's own,
                // in 32 bits, which wrap at 4 GB as the guest's do.
                if (operand.Memory.Guest && (operand.Memory.Scale != 0 || operand.Memory.Displacement != 0 || operand.Memory.Adds))
                {
                    if (m_Environment.Based)
                    {
                        return "its guest memory is at a scale, a register added or a displacement, which based addressing has not";
                    }
                    const x86::Gp address = x86::gpd(operand.Memory.Base.Host.Number);
                    if (operand.Memory.Adds)
                    {
                        out = x86::ptr(x86::gpd(operand.Memory.Added.Host.Number), address, operand.Memory.Scale, operand.Memory.Displacement, operand.Memory.Size);
                    }
                    else if (operand.Memory.Scale == 0)
                    {
                        out = x86::ptr(address, operand.Memory.Displacement, operand.Memory.Size);
                    }
                    else
                    {
                        x86::Mem scaled = x86::ptr(static_cast<std::uint64_t>(static_cast<std::uint32_t>(operand.Memory.Displacement)), address, operand.Memory.Scale, operand.Memory.Size);
                        scaled.set_addr_abs();
                        out = scaled;
                    }
                    return std::nullopt;
                }
                if (operand.Memory.Guest && m_Environment.Based)
                {
                    out = x86::ptr(x86::gpq(Base.Number), base, 0, 0, operand.Memory.Size);
                    return std::nullopt;
                }
                if (operand.Memory.Adds)
                {
                    out = x86::ptr(base, x86::gpq(operand.Memory.Added.Host.Number), operand.Memory.Scale, operand.Memory.Displacement, operand.Memory.Size);
                    return std::nullopt;
                }
                out = x86::ptr(base, operand.Memory.Displacement, operand.Memory.Size);
                return std::nullopt;
            }

            // A spill slot's cell as memory, the instruction's bits of it from its first.
            Problem encodeSlot(const Operand& operand, std::uint8_t width, asmjit::Operand& out)
            {
                if (operand.Slot >= m_Lowering.SlotCount)
                {
                    return std::format("s{} is not in the frame", operand.Slot);
                }
                if (width == 0 || width % 8 != 0 || width / 8 > CellSize)
                {
                    return std::format("its spill slot is read as {} bits", width);
                }
                out = x86::ptr(x86::rsp, CellsOffset + CellSize * static_cast<std::int32_t>(operand.Slot), width / 8u);
                return std::nullopt;
            }

            // The immediate's low width bits, as the instruction's encoding extends them.
            Problem encodeImmediate(const Operand& operand, std::uint8_t width, asmjit::Operand& out)
            {
                const unsigned unused = 64u - width;
                out = imm(static_cast<std::int64_t>(static_cast<std::uint64_t>(operand.Immediate) << unused) >> unused);
                return std::nullopt;
            }

            Problem encodeLabel(const Operand& operand, std::uint8_t, asmjit::Operand& out)
            {
                if (operand.Label >= m_Labels.size())
                {
                    return std::format("L{} is not in the block", operand.Label);
                }
                m_Named[operand.Label] = true;
                out = m_Labels[operand.Label];
                return std::nullopt;
            }

            using OperandEncoder = Problem (Encoder::*)(const Operand&, std::uint8_t, asmjit::Operand&);

            // In OperandKind's order.
            static constexpr std::array<OperandEncoder, OperandKindCount> OperandTable = { &Encoder::unplaced, &Encoder::unplaced, &Encoder::encodeRegister, &Encoder::encodeMemory, &Encoder::encodeImmediate, &Encoder::encodeSlot, &Encoder::encodeLabel };

            // An instruction of the guest's entries: the host's stack as one is what
            // the encoding is of, and names nothing; an immediate is the register of
            // the stack it numbers from the top; memory is the instruction's bits there,
            // and the guest's names the landing a fault there goes to; and one that names
            // nothing names the top where its encoding does, TopNamedTable.
            Problem entry(const Instruction& instruction)
            {
                const lower::Host& description = amd64::host(m_Environment.Based);
                const bool guest = std::ranges::any_of(std::span(instruction.Operands.data(), instruction.OperandCount), [](const Operand& operand)
                {
                    return operand.Kind == OperandKind::Memory && operand.Memory.Guest;
                });
                if ((instruction.Landing != NoLabel) != guest)
                {
                    return std::format("{} names a landing where it is of no memory of the guest's, or none where it is", nameOf(description, instruction));
                }
                const std::uint32_t start = offset();
                std::array<asmjit::Operand, MaxOperandCount> operands{};
                std::uint32_t count = 0;
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Kind == OperandKind::Host && operand.Host == FloatStack)
                    {
                        continue;
                    }
                    if (operand.Kind == OperandKind::Slot || operand.Kind == OperandKind::Memory)
                    {
                        if (Problem problem = (this->*OperandTable[static_cast<std::size_t>(operand.Kind)])(operand, instruction.Width, operands[count++]))
                        {
                            return std::format("{}'s operand {}: {}", nameOf(description, instruction), i, *problem);
                        }
                        continue;
                    }
                    if (operand.Kind != OperandKind::Immediate || operand.Immediate < 0 || operand.Immediate >= description.StackDepth)
                    {
                        return std::format("{}'s operand {} numbers no register of the x87 stack", nameOf(description, instruction), i);
                    }
                    operands[count++] = x86::st(static_cast<std::uint32_t>(operand.Immediate));
                }
                if (count == 0 && TopNamedTable[instruction.Code])
                {
                    operands[count++] = x86::st(0);
                }
                if (m_Assembler.emit_op_array(InstructionTable[instruction.Code], operands.data(), count) != asmjit::Error::kOk)
                {
                    return std::format("{} has no encoding with its operands", nameOf(description, instruction));
                }
                if (guest)
                {
                    return landed(instruction, start);
                }
                return std::nullopt;
            }

            // An entry computed with the top into another, the top dropped right after:
            // the x87's popping form of the computation, FADDP ST(i) and so on, whose
            // opcodes are the same computations' with DE for DC,
            // one instruction for two. Whether it encoded them, or nothing where it
            // could not.
            std::optional<bool> popped(const Instruction& computed, const Instruction& next)
            {
                struct PoppedForm
                {
                    Code Computed;
                    InstId Popped;
                };

                static constexpr std::array<PoppedForm, 6> PoppedFormTable = { {
                    { Code::AddEntry, x86::Inst::kIdFaddp },
                    { Code::SubtractEntry, x86::Inst::kIdFsubp },
                    { Code::SubtractEntryReversed, x86::Inst::kIdFsubrp },
                    { Code::MultiplyEntry, x86::Inst::kIdFmulp },
                    { Code::DivideEntry, x86::Inst::kIdFdivp },
                    { Code::DivideEntryReversed, x86::Inst::kIdFdivrp },
                } };
                if (computed.Kind != InstructionKind::Host || next.Kind != InstructionKind::Host || next.Code != codeOf(Code::DropEntry) || computed.OperandCount != 3)
                {
                    return false;
                }
                const auto form = std::ranges::find(PoppedFormTable, static_cast<Code>(computed.Code), &PoppedForm::Computed);
                const Operand& written = computed.Operands[1];
                const Operand& read = computed.Operands[2];
                if (form == PoppedFormTable.end() || written.Kind != OperandKind::Immediate || read.Kind != OperandKind::Immediate || read.Immediate != 0 || written.Immediate <= 0 || written.Immediate >= 8)
                {
                    return false;
                }
                if (m_Assembler.emit(form->Popped, x86::st(static_cast<std::uint32_t>(written.Immediate))) != asmjit::Error::kOk)
                {
                    return std::nullopt;
                }
                return true;
            }

            // The flags whole, which no one instruction moves: through the host's stack,
            // below the frame. And those that only say what the flags are, which have no
            // code.
            Problem flags(const Instruction& instruction)
            {
                const auto code = static_cast<Code>(instruction.Code);
                if (code == Code::EnterFlags)
                {
                    m_Status = true;
                }
                if (code != Code::ReadFlags && code != Code::WriteFlags && code != Code::ImageFlags)
                {
                    return std::nullopt;
                }
                const Operand& operand = instruction.Operands[0];
                if (instruction.OperandCount != 1 || operand.Kind != OperandKind::Host || operand.Host.Class != RegisterClass::General)
                {
                    return std::format("{}'s operand is not a general register of the host's", nameOf(amd64::host(m_Environment.Based), instruction));
                }
                const x86::Gp reg = x86::gpq(operand.Host.Number);
                // Read only, never written back: LAHF, which PUSHFQ takes twice as long as.
                if (code == Code::ImageFlags)
                {
                    if (reg.id() == x86::rax.id())
                    {
                        m_Assembler.lahf();
                        return std::nullopt;
                    }
                    m_Assembler.push(x86::rax);
                    m_Assembler.lahf();
                    m_Assembler.mov(reg.r32(), x86::eax);
                    m_Assembler.pop(x86::rax);
                    return std::nullopt;
                }
                if (m_Environment.StatusBytes)
                {
                    code == Code::ReadFlags ? readStatus(reg) : writeStatus(reg);
                    return std::nullopt;
                }
                if (code == Code::ReadFlags)
                {
                    m_Assembler.pushfq();
                    m_Assembler.pop(reg);
                }
                else
                {
                    m_Assembler.push(reg);
                    m_Assembler.popfq();
                }
                return std::nullopt;
            }

            // The status flags into the register as PUSHFQ has them, the others clear but
            // bit 1, which is always set: LAHF's five in the low byte, and the overflow
            // flag, SETO's, shifted to bit 11. In RAX, kept on the host's stack below the
            // frame where it is not the register; nothing here changes the flags.
            void readStatus(const x86::Gp& reg)
            {
                const bool own = reg.id() == x86::rax.id();
                if (!own)
                {
                    m_Assembler.push(x86::rax);
                }
                m_Assembler.seto(x86::al);
                m_Assembler.movzx(x86::eax, x86::al);
                m_Assembler.lea(x86::eax, x86::ptr(0, x86::rax, 3));
                m_Assembler.lahf();
                m_Assembler.xchg(x86::al, x86::ah);
                m_Assembler.movzx(reg.r32(), x86::ax);
                if (!own)
                {
                    m_Assembler.pop(x86::rax);
                }
            }

            // The flags made the status bits of the register, as PUSHFQ has them: the
            // overflow flag by an addition that overflows where bit 11 is set, then SAHF,
            // which leaves it, the others from the low byte. In RAX, kept on the host's
            // stack below the frame, where the register is read from where it is RAX.
            void writeStatus(const x86::Gp& reg)
            {
                const bool own = reg.id() == x86::rax.id();
                m_Assembler.push(x86::rax);
                if (!own)
                {
                    m_Assembler.mov(x86::eax, reg.r32());
                }
                m_Assembler.shr(x86::eax, 11);
                m_Assembler.and_(x86::eax, 1);
                m_Assembler.add(x86::al, 0x7F);
                if (own)
                {
                    m_Assembler.mov(x86::eax, x86::dword_ptr(x86::rsp));
                }
                else
                {
                    m_Assembler.mov(x86::eax, reg.r32());
                }
                m_Assembler.xchg(x86::al, x86::ah);
                m_Assembler.sahf();
                m_Assembler.pop(x86::rax);
            }

            Problem host(const Instruction& instruction)
            {
                const lower::Host& description = amd64::host(m_Environment.Based);
                if (instruction.Code >= description.Instructions.size() || instruction.OperandCount > MaxOperandCount)
                {
                    return std::format("instruction {} is not amd64's", instruction.Code);
                }
                const HostInstruction& known = description.Instructions[instruction.Code];
                if (EntryTable[instruction.Code])
                {
                    return entry(instruction);
                }
                if (instruction.Code >= codeOf(Code::ReadFlags))
                {
                    return flags(instruction);
                }
                if (instruction.Code >= codeOf(Code::StoreString) && instruction.Code <= codeOf(Code::MoveStringDownWhere))
                {
                    return repeated(instruction);
                }
                if (instruction.Code == codeOf(Code::MarkPages))
                {
                    return markPages(instruction);
                }
                // LAHF, whose encoding names AH alone.
                if (instruction.Code == codeOf(Code::StatusIntoHigh))
                {
                    const Operand& operand = instruction.Operands[0];
                    if (instruction.OperandCount != 1 || operand.Kind != OperandKind::Host || operand.Host != HostRegister{ RegisterClass::General, 0 })
                    {
                        return std::format("{}'s operand is not RAX", nameOf(description, instruction));
                    }
                    m_Assembler.lahf();
                    return std::nullopt;
                }
                std::array<asmjit::Operand, MaxOperandCount> operands{};
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (Problem problem = (this->*OperandTable[static_cast<std::size_t>(operand.Kind)])(operand, known.widthOf(i, instruction.Width), operands[i]))
                    {
                        return std::format("{}'s operand {}: {}", nameOf(description, instruction), i, *problem);
                    }
                }
                const Conditioned conditioned = ConditionedTable[instruction.Code];
                if (conditioned != nullptr && instruction.FlagCondition >= ConditionCount)
                {
                    return std::format("{} has condition {}, which is not amd64's", known.Name, instruction.FlagCondition);
                }
                InstId encoded = conditioned != nullptr ? conditioned(static_cast<x86::CondCode>(instruction.FlagCondition)) : InstructionTable[instruction.Code];
                // RAX's sign into RDX's 64 bits: cqo, cdq's other width.
                if (instruction.Code == codeOf(Code::SignIntoHigh) && instruction.Width == 64)
                {
                    encoded = x86::Inst::kIdCqo;
                }
                const std::uint32_t start = offset();
                // The ones whose encodings name their one operand twice: a register
                // cleared by itself, or less itself and the carry.
                std::uint32_t count = instruction.OperandCount;
                const bool itself = instruction.Code == codeOf(Code::ZeroVector) || instruction.Code == codeOf(Code::Zero) || instruction.Code == codeOf(Code::BorrowMask);
                if (itself && count == 1)
                {
                    operands[count++] = operands[0];
                }
                // The byte above a register's lowest, which only RAX to RBX name.
                if (instruction.Code == codeOf(Code::TestHigh))
                {
                    const Operand& operand = instruction.Operands[0];
                    if (operand.Kind != OperandKind::Host || operand.Host.Class != RegisterClass::General || operand.Host.Number >= HighByteRegisters)
                    {
                        return std::format("{}'s operand is not RAX to RBX", nameOf(description, instruction));
                    }
                    operands[0] = x86::gpb_hi(operand.Host.Number);
                }
                // And those of the x87 stack whose encodings name one of its registers:
                // the top against the one below it, and the top popped into itself.
                if (instruction.Code == codeOf(Code::CompareStack) && count == 0)
                {
                    operands[count++] = x86::st(1);
                }
                if (instruction.Code == codeOf(Code::DropStack) && count == 0)
                {
                    operands[count++] = x86::st(0);
                }
                // And the register an immediate numbers from the top.
                if (instruction.Code == codeOf(Code::CopyStack) || instruction.Code == codeOf(Code::ReplaceStack))
                {
                    const std::int64_t number = instruction.Operands[0].Immediate;
                    if (count != 1 || instruction.Operands[0].Kind != OperandKind::Immediate || number < 0 || number >= description.StackDepth)
                    {
                        return std::format("{} numbers no register of the x87 stack", nameOf(description, instruction));
                    }
                    operands[0] = x86::st(static_cast<std::uint32_t>(number));
                }
                // LEA's address, of the registers' 64 bits: what it leaves is of its Width.
                if (instruction.Code == codeOf(Code::ScaleAddress))
                {
                    const std::int64_t scale = instruction.Operands[2].Immediate;
                    if (count != 3 || !operands[1].is_reg() || scale < 1 || scale > 3)
                    {
                        return std::format("{} scales no register by 2, 4 or 8", nameOf(description, instruction));
                    }
                    // By 2, the register added to itself: no displacement to encode.
                    const x86::Gp index = x86::gpq(operands[1].as<x86::Gp>().id());
                    operands[1] = scale == 1 ? x86::ptr(index, index) : x86::ptr_abs(0, index, static_cast<std::uint32_t>(scale));
                    count = 2;
                }
                if (instruction.Code == codeOf(Code::IndexAddress))
                {
                    const auto packed = static_cast<std::uint64_t>(instruction.Operands[3].Immediate);
                    const auto shift = static_cast<std::uint32_t>(packed >> 32);
                    if (count != 4 || !operands[1].is_reg() || !operands[2].is_reg() || shift > 3)
                    {
                        return std::format("{} adds no register to one scaled by 1 to 8", nameOf(description, instruction));
                    }
                    operands[1] = x86::ptr(x86::gpq(operands[1].as<x86::Gp>().id()), x86::gpq(operands[2].as<x86::Gp>().id()), shift, static_cast<std::int32_t>(static_cast<std::uint32_t>(packed)));
                    count = 2;
                }
                if (instruction.Code == codeOf(Code::AddAddress) || instruction.Code == codeOf(Code::AddAddressImmediate))
                {
                    if (count != 3 || !operands[1].is_reg())
                    {
                        return std::format("{} adds no register", nameOf(description, instruction));
                    }
                    const x86::Gp base = x86::gpq(operands[1].as<x86::Gp>().id());
                    if (instruction.Code == codeOf(Code::AddAddress))
                    {
                        operands[1] = x86::ptr(base, x86::gpq(operands[2].as<x86::Gp>().id()));
                    }
                    else
                    {
                        operands[1] = x86::ptr(base, static_cast<std::int32_t>(instruction.Operands[2].Immediate));
                    }
                    count = 2;
                }
                if (reachesShort(instruction))
                {
                    m_Assembler.short_();
                }
                if (const std::optional<bool> stored = accumulatorAbsolute(instruction))
                {
                    // MOV between AL, AX or EAX and a guest address alone: its 32 bits after
                    // the opcode, which the address size prefix has the processor
                    // zero-extend, as the direct translator encodes it.
                    if (instruction.Width == 16)
                    {
                        m_Assembler.embed_uint8(0x66);
                    }
                    m_Assembler.embed_uint8(0x67);
                    m_Assembler.embed_uint8(static_cast<std::uint8_t>((*stored ? 0xA2 : 0xA0) + (instruction.Width == 8 ? 0 : 1)));
                    const Operand& memory = instruction.Operands[*stored ? 0 : 1];
                    m_Assembler.embed_uint32(static_cast<std::uint32_t>(memory.Memory.Displacement));
                }
                else if (m_Assembler.emit_op_array(encoded, operands.data(), count) != asmjit::Error::kOk)
                {
                    return std::format("{} has no encoding with its operands", nameOf(description, instruction));
                }
                if (instruction.Landing != NoLabel)
                {
                    return landed(instruction, start);
                }
                return std::nullopt;
            }

            // REP STOS or REP MOVS of Width bits, in RDI, RCX and RAX or RSI, with 32-bit
            // addressing: EDI, ESI and ECX, which wrap at 4 GB as the guest's addresses
            // do. Downward where RCX is negative, with STD and NEG before and CLD after,
            // branches of the encoder's own; or, of the conditional ones, with STD where
            // the flags hold by the condition. A fault goes on at its landing.
            Problem repeated(const Instruction& instruction)
            {
                const lower::Host& description = amd64::host(m_Environment.Based);
                const bool stores = instruction.Code == codeOf(Code::StoreString) || instruction.Code == codeOf(Code::StoreStringDownWhere);
                const bool directed = instruction.Code == codeOf(Code::StoreStringDownWhere) || instruction.Code == codeOf(Code::MoveStringDownWhere);
                const auto in = [&](std::uint32_t i, std::uint8_t number)
                {
                    const Operand& operand = instruction.Operands[i];
                    return operand.Kind == OperandKind::Host && operand.Host == HostRegister{ RegisterClass::General, number };
                };
                const std::uint32_t bytes = instruction.Width / 8;
                if (instruction.OperandCount != 4 || !in(0, 7) || !in(1, 1) || !in(2, stores ? 0 : 6) || (bytes != 1 && bytes != 2 && bytes != 4) || m_Environment.Based)
                {
                    return std::format("{} is not of RDI, RCX and {} in 32-bit addressing", nameOf(description, instruction), stores ? "RAX" : "RSI");
                }
                if (directed && instruction.FlagCondition >= ConditionCount)
                {
                    return std::format("{} has condition {}, which is not amd64's", nameOf(description, instruction), instruction.FlagCondition);
                }
                const std::uint32_t start = offset();
                const Label upward = m_Assembler.new_label();
                if (directed)
                {
                    m_Assembler.short_().j(x86::negate_cond(static_cast<x86::CondCode>(instruction.FlagCondition)), upward);
                    m_Assembler.std();
                }
                else
                {
                    m_Assembler.test(x86::rcx, x86::rcx);
                    m_Assembler.short_().jns(upward);
                    m_Assembler.std();
                    m_Assembler.neg(x86::rcx);
                }
                m_Assembler.bind(upward);
                const x86::Mem to = x86::ptr(x86::edi, 0, bytes);
                const asmjit::Operand from = stores ? asmjit::Operand(bytes == 1 ? x86::Gp(x86::al) : bytes == 2 ? x86::Gp(x86::ax)
                                                                                                                 : x86::Gp(x86::eax))
                                                    : asmjit::Operand(x86::ptr(x86::esi, 0, bytes));
                m_Assembler.rep();
                if (m_Assembler.emit(stores ? x86::Inst::kIdStos : x86::Inst::kIdMovs, to, from) != asmjit::Error::kOk)
                {
                    return std::format("{} has no encoding", nameOf(description, instruction));
                }
                m_Assembler.cld();
                if (instruction.Landing == NoLabel)
                {
                    return std::format("{} names no landing", nameOf(description, instruction));
                }
                return landed(instruction, start);
            }

            // The marks' bytes from the page in operand 0 to that in operand 1, where the
            // count in operand 2 is not zero: a loop that leaves operand 0 one past
            // operand 1.
            Problem markPages(const Instruction& instruction)
            {
                const lower::Host& description = amd64::host(m_Environment.Based);
                std::array<asmjit::Operand, 4> operands{};
                for (std::uint32_t i = 0; i < 4; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    const std::uint8_t width = i == 3 ? 8 : i == 2 ? 64
                                                                   : 32;
                    const OperandKind kind = i == 3 ? OperandKind::Memory : i == 2 && operand.Kind == OperandKind::Immediate ? OperandKind::Immediate
                                                                                                                             : OperandKind::Host;
                    if (i >= instruction.OperandCount || operand.Kind != kind)
                    {
                        return std::format("{}'s operand {} is not placed", nameOf(description, instruction), i);
                    }
                    if (Problem problem = (this->*OperandTable[static_cast<std::size_t>(operand.Kind)])(operand, width, operands[i]))
                    {
                        return std::format("{}'s operand {}: {}", nameOf(description, instruction), i, *problem);
                    }
                }
                const x86::Gp page = operands[0].as<x86::Gp>();
                const x86::Gp last = operands[1].as<x86::Gp>();
                const Label next = m_Assembler.new_label();
                const Label none = m_Assembler.new_label();
                if (operands[2].is_imm())
                {
                    if (operands[2].as<asmjit::Imm>().value() == 0)
                    {
                        return std::nullopt;
                    }
                }
                else
                {
                    const x86::Gp count = operands[2].as<x86::Gp>();
                    m_Assembler.test(count, count);
                    m_Assembler.short_().jz(none);
                }
                m_Assembler.bind(next);
                m_Assembler.mov(operands[3].as<x86::Mem>(), GuestWrites::Written);
                m_Assembler.inc(page);
                m_Assembler.cmp(page, last);
                m_Assembler.short_().jbe(next);
                m_Assembler.bind(none);
                return std::nullopt;
            }

            // Of one that may fault, encoded from start: its code, and the landing it
            // names, whose offset is known once the block is encoded.
            Problem landed(const Instruction& instruction, std::uint32_t start)
            {
                if (instruction.Landing >= m_Labels.size())
                {
                    return std::format("{}'s landing L{} is not in the block", nameOf(amd64::host(m_Environment.Based), instruction), instruction.Landing);
                }
                m_Out.Accesses.push_back({ .Start = start, .End = offset(), .Landing = 0 });
                m_Landings.push_back(instruction.Landing);
                m_Named[instruction.Landing] = true;
                return std::nullopt;
            }

            // Of a MOV between the accumulator, AL, AX or EAX, and the guest's memory at an
            // address alone: whether it stores there. None of any other instruction.
            std::optional<bool> accumulatorAbsolute(const Instruction& instruction) const
            {
                if (instruction.Code != codeOf(Code::Mov) || instruction.OperandCount != 2 || (instruction.Width != 8 && instruction.Width != 16 && instruction.Width != 32) || m_Environment.Based)
                {
                    return std::nullopt;
                }
                const auto accumulator = [](const Operand& operand)
                {
                    return operand.Kind == OperandKind::Host && operand.Host.Class == RegisterClass::General && operand.Host.Number == 0;
                };
                const auto absolute = [](const Operand& operand)
                {
                    return operand.Kind == OperandKind::Memory && operand.Memory.Guest && operand.Memory.Absolute;
                };
                if (absolute(instruction.Operands[0]) && accumulator(instruction.Operands[1]))
                {
                    return true;
                }
                if (accumulator(instruction.Operands[0]) && absolute(instruction.Operands[1]))
                {
                    return false;
                }
                return std::nullopt;
            }

            // Whether the instruction, one that goes to a label bound after it, reaches it by
            // a displacement of 8 bits: what is encoded in between, at most as many bytes as
            // each kind of instruction there may take, is short enough.
            bool reachesShort(const Instruction& instruction) const
            {
                // The most bytes of each kind of instruction, in InstructionKind's order, an
                // exit's by its code below: a marker's with a hook's or a watch's code, a
                // host instruction's with the flags moved whole.
                static constexpr std::array<std::uint32_t, InstructionKindCount> MostBytesTable = { 16, 48, 96, 0, 24, 0 };
                // An exit's, in ExitCode's order, with its frame dropped, and where it is
                // linked, the code that leaves for the dispatcher until it is.
                static constexpr std::array<std::uint32_t, ExitCodeCount> MostExitBytesTable = { 16, 16, 56, 48, 32, 64, 160, 160, 32, 16 };
                constexpr std::uint32_t Reach = 127;
                const auto named = std::ranges::find_if(instruction.Operands.begin(), instruction.Operands.begin() + instruction.OperandCount, [](const Operand& operand)
                {
                    return operand.Kind == OperandKind::Label;
                });
                if (named == instruction.Operands.begin() + instruction.OperandCount || named->Label >= m_Labels.size() || m_Assembler.code()->is_label_bound(m_Labels[named->Label]))
                {
                    return false;
                }
                const std::vector<Instruction>& instructions = m_Lowering.Code.Instructions;
                std::uint32_t bytes = 0;
                for (std::size_t index = m_Index + 1; index < instructions.size(); index++)
                {
                    // Past the exit to the next segment's code, the label is after every
                    // segment's.
                    if (index > m_Continuing)
                    {
                        return false;
                    }
                    const Instruction& next = instructions[index];
                    if (next.Kind == InstructionKind::Label && next.Detail == named->Label)
                    {
                        return true;
                    }
                    bytes += next.Kind == InstructionKind::Exit ? MostExitBytesTable[static_cast<std::size_t>(next.Exit)] : MostBytesTable[static_cast<std::size_t>(next.Kind)];
                    if (bytes > Reach)
                    {
                        return false;
                    }
                }
                return false;
            }

            // In InstructionKind's order.
            static constexpr std::array<KindEncoder, InstructionKindCount> KindTable = { &Encoder::copy, &Encoder::marker, &Encoder::call, &Encoder::exit, &Encoder::host, &Encoder::label };

            x86::Assembler& m_Assembler;
            const Lowering& m_Lowering;
            const EncoderEnvironment& m_Environment;
            Encoding& m_Out;
            std::size_t m_Start;
            Label m_Leave;
            // The block's labels, by their numbers, whether an instruction encoded so far
            // named each, and for each of the guarded accesses told so far, the number of
            // its landing.
            std::vector<Label>& m_Labels;
            std::vector<bool>& m_Named;
            std::vector<std::uint32_t>& m_Landings;
            // Of each label, where it is a landing that is the stubs' exit alone: the
            // access's Landing for it, ExitLanding or ExitStatusLanding; else zero.
            std::vector<std::uint32_t>& m_Exits;
            // The instruction before the one being encoded, if any, and that one's index.
            const Instruction* m_Before = nullptr;
            std::size_t m_Index = 0;
            // Whether the instruction being encoded is the block's last.
            bool m_Last = false;
            // Whether an exit as recorded was encoded.
            bool m_Records = false;
            // Whether the block is the translation's last segment, see Encoder.
            bool m_Final = false;
            // Whether the block makes a frame, see frameSize.
            bool m_Framed = true;
            // Whether the block has the guest's status flags in the host's at its edges: it
            // is entered so, by an EnterFlags.
            bool m_Status = false;
            // The exit that goes on at the next segment's code, which follows the block's
            // own, if any: see EncoderEnvironment::Continuation.
            std::size_t m_Continuing = NoContinuing;
            // What the exits keep off the way the code goes on, to go after every
            // segment's own code.
            std::vector<std::pair<std::uint32_t, std::function<void()>>>& m_Cold;
            // The first of the block's guarded accesses in Encoding::Accesses.
            std::size_t m_AccessesFrom = 0;
            // Where each instruction's code starts and ends, where offsets are asked for.
            std::vector<std::uint32_t>& m_Starts;
            std::vector<std::uint32_t>& m_Ends;
            std::vector<std::uint32_t>& m_OffWayBytes;
        };
    }

    std::optional<Failure> encode(x86::Assembler& assembler, std::span<const EncodedSegment> segments, Encoding& out, std::optional<std::size_t> origin)
    {
        // The code points at them, so they must not move as they are added.
        std::size_t calls = 0;
        for (const EncodedSegment& segment : segments)
        {
            calls += segment.Code->Code.Calls.size();
        }
        out.Operations.reserve(out.Operations.size() + calls);
        const std::size_t start = origin.value_or(assembler.offset());
        // A segment's each, kept from translation to translation; grown before any
        // encoder holds one.
        thread_local std::vector<EncoderScratch> s_Scratch;
        if (s_Scratch.size() < segments.size())
        {
            s_Scratch.resize(segments.size());
        }
        std::vector<Encoder> encoders;
        encoders.reserve(segments.size());
        for (std::size_t index = 0; index < segments.size(); index++)
        {
            const EncodedSegment& segment = segments[index];
            encoders.emplace_back(assembler, *segment.Code, segment.Environment, out, start, index + 1 == segments.size(), s_Scratch[index]);
            if (std::optional<Failure> failure = encoders.back().hot())
            {
                return failure;
            }
        }
        if (encoders.empty())
        {
            return std::nullopt;
        }
        // The last segment's cold code first, after its hot code, which may fall into it.
        if (std::optional<Failure> failure = encoders.back().cold())
        {
            return failure;
        }
        for (std::size_t index = 0; index + 1 < encoders.size(); index++)
        {
            if (std::optional<Failure> failure = encoders[index].cold())
            {
                return failure;
            }
        }
        for (Encoder& encoder : encoders)
        {
            if (std::optional<Failure> failure = encoder.finish())
            {
                return failure;
            }
        }
        // In the code's order, as CodeCache looks them up: a segment's cold code follows
        // every segment's hot code.
        std::ranges::sort(out.Probes, {}, &StackProbe::Start);
        return std::nullopt;
    }
}
