#include "lower/amd64/Encoder.hpp"

#include "execute/ThreadContext.hpp"
#include "execute/amd64/HostCall.hpp"
#include "lower/RecordedExit.hpp"
#include "lower/amd64/Host.hpp"

#include <bjit/Recompiler.hpp>

#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <string>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;

        using Problem = std::optional<std::string>;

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

        // R14, which no edge has guest state in: the direct translator's scratch too.
        const x86::Gp Scratch = x86::r14;
        // Where a handler returns the operation that runs next, or null where it ended the
        // block.
        const x86::Gp Returned = x86::rax;

        // As the direct translator's: a five-byte no-op, which a watch's jump replaces
        // whole.
        constexpr std::uint8_t PatchPoint[PatchPointSize] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };

        x86::Mem contextField(std::size_t offset, std::uint32_t size)
        {
            return x86::ptr(x86::gpq(Context.Number), static_cast<std::int32_t>(offset), size);
        }

        x86::Mem frameField(std::size_t offset)
        {
            return x86::qword_ptr(x86::rsp, FrameOffset + static_cast<std::int32_t>(offset));
        }

        class Encoder
        {
        public:
            Encoder(x86::Assembler& assembler, const Lowering& lowering, const EncoderEnvironment& environment, Encoding& out) :
                m_Assembler(assembler),
                m_Lowering(lowering),
                m_Environment(environment),
                m_Out(out),
                m_Start(assembler.offset()),
                m_Leave(assembler.new_label())
            {
                // The code points at them, so they must not move as they are added.
                m_Out.Operations.reserve(lowering.Code.Calls.size());
            }

            std::optional<Failure> run()
            {
                const Block& block = m_Lowering.Code;
                for (std::uint32_t index = 0; index < block.Instructions.size(); index++)
                {
                    const Instruction& instruction = block.Instructions[index];
                    m_Last = index + 1 == block.Instructions.size();
                    if (Problem problem = (this->*KindTable[static_cast<std::size_t>(instruction.Kind)])(instruction))
                    {
                        return Failure{ .Stage = "encoder", .Operation = instruction.Operation, .Form = {}, .Reason = std::format("instruction {}: {}", index, *problem) };
                    }
                }
                leave();
                return std::nullopt;
            }

        private:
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

            Problem storeVector(HostRegister reg, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.movups(memory, x86::xmm(reg.Number));
                return std::nullopt;
            }

            Problem loadVector(HostRegister reg, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.movups(x86::xmm(reg.Number), memory);
                return std::nullopt;
            }

            // The flags are the guest's until stored, and the host's code's after: the
            // host's ABIs have the direction flag clear.
            Problem storeFlags(HostRegister, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.pushfq();
                m_Assembler.pop(memory);
                m_Assembler.cld();
                return std::nullopt;
            }

            Problem loadFlags(HostRegister, const x86::Mem& memory, std::uint8_t)
            {
                m_Assembler.push(memory);
                m_Assembler.popfq();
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
            // register has none: Stacking will place those.
            static constexpr std::array<CopyEncoder, RegisterClassCount> StoreTable = { &Encoder::storeGeneral, &Encoder::storeVector, nullptr, &Encoder::storeFlags, &Encoder::storeVectorControl, &Encoder::storeFloatControl };
            static constexpr std::array<CopyEncoder, RegisterClassCount> LoadTable = { &Encoder::loadGeneral, &Encoder::loadVector, nullptr, &Encoder::loadFlags, &Encoder::loadVectorControl, &Encoder::loadFloatControl };

            Problem copy(const Instruction& instruction)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                const bool store = to.Kind == OperandKind::Memory && from.Kind == OperandKind::Host;
                const bool load = to.Kind == OperandKind::Host && from.Kind == OperandKind::Memory;
                if (!store && !load)
                {
                    return "a copy that is not between a host register and memory has no encoding";
                }
                const HostRegister reg = store ? from.Host : to.Host;
                const Memory& place = store ? to.Memory : from.Memory;
                if (place.Base.Class != RegisterClass::General)
                {
                    return "memory is not addressed by a general register";
                }
                const CopyEncoder encoder = (store ? StoreTable : LoadTable)[static_cast<std::size_t>(reg.Class)];
                if (encoder == nullptr)
                {
                    return "a register of this class has no copy";
                }
                return (this->*encoder)(reg, x86::ptr(x86::gpq(place.Base.Number), place.Displacement, place.Size), place.Size);
            }

            Problem marker(const Instruction& instruction)
            {
                const Marker& marker = m_Lowering.Code.Markers[instruction.Detail];
                m_Out.Instructions.emplace_back(offset(), marker.At);
                m_Assembler.mov(contextField(offsetof(ThreadContext, EIP), 4), marker.At);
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
                    m_Out.PatchPoints.emplace_back(offset(), marker.At);
                    m_Assembler.embed(PatchPoint, sizeof(PatchPoint));
                }
                return std::nullopt;
            }

            // Makes the frame, before the first call: a call leaves the flags as it may,
            // so making it may too. Frames of more than a page touch each page on the way
            // down, for hosts whose stacks grow a page at a time.
            void frame()
            {
                const std::int32_t size = aligned(static_cast<std::size_t>(CellsOffset) + static_cast<std::size_t>(CellSize) * (m_Lowering.Places.SlotCount + 1));
                for (std::int32_t page = PageSize; page < size; page += PageSize)
                {
                    m_Assembler.test(x86::byte_ptr(x86::rsp, -page), 0);
                }
                m_Assembler.lea(x86::rsp, x86::ptr(x86::rsp, -size));
                m_Assembler.and_(x86::rsp, -FrameAlignment);
                m_Assembler.lea(Scratch, x86::ptr(x86::rsp, CellsOffset));
                m_Assembler.mov(frameField(offsetof(bil::Frame, Values)), Scratch);
                m_Assembler.mov(frameField(offsetof(bil::Frame, State)), x86::gpq(Context.Number));
                m_Assembler.lea(Scratch, x86::ptr(x86::rsp, ExitOffset));
                m_Assembler.mov(frameField(offsetof(bil::Frame, Exit)), Scratch);
                m_Assembler.mov(frameField(offsetof(bil::Frame, Current)), 0);
                m_Assembler.mov(frameField(offsetof(bil::Frame, Journal)), 0);
                m_Framed = true;
            }

            Problem call(const Instruction& instruction)
            {
                if (!m_Framed)
                {
                    frame();
                }
                const GenericCall& generic = m_Lowering.Code.Calls[instruction.Detail];
                const Placement& places = m_Lowering.Places;
                // An operation without a result has the spare cell as its own, which no
                // handler writes and nothing reads.
                bil::Instruction& operation = m_Out.Operations.emplace_back(bil::Instruction{ .Run = generic.Run, .Result = places.SlotCount, .Operands = {}, .Immediate = generic.Immediate, .Auxiliary = generic.Auxiliary, .Source = generic.Source });
                std::uint32_t read = 0;
                for (std::uint32_t i = 0; i < instruction.OperandCount; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    if (operand.Access == Access::Write)
                    {
                        operation.Result = places.Slot[operand.Virtual];
                    }
                    else if (read == operation.Operands.size())
                    {
                        return "a call reads more operands than an operation has";
                    }
                    else
                    {
                        operation.Operands[read++] = places.Slot[operand.Virtual];
                    }
                }
                m_Assembler.mov(bjit::amd64::hostArgument(0), reinterpret_cast<std::uint64_t>(&operation));
                m_Assembler.lea(bjit::amd64::hostArgument(1), x86::ptr(x86::rsp, FrameOffset));
                m_Assembler.mov(Scratch, reinterpret_cast<std::uint64_t>(generic.Run));
                bjit::amd64::callHost(m_Assembler, Scratch);
                return std::nullopt;
            }

            Problem exit(const Instruction& instruction)
            {
                if (instruction.Condition == ExitCondition::Ended)
                {
                    m_Assembler.test(Returned, Returned);
                    m_Assembler.jz(m_Leave);
                }
                // The block's last instruction falls into the code that leaves.
                else if (!m_Last)
                {
                    m_Assembler.jmp(m_Leave);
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
                bjit::amd64::callHost(m_Assembler, Scratch);
                m_Assembler.jmp(imm(m_Environment.LeaveStub));
            }

            using KindEncoder = Problem (Encoder::*)(const Instruction&);

            // In InstructionKind's order.
            static constexpr std::array<KindEncoder, 4> KindTable = { &Encoder::copy, &Encoder::marker, &Encoder::call, &Encoder::exit };

            x86::Assembler& m_Assembler;
            const Lowering& m_Lowering;
            const EncoderEnvironment& m_Environment;
            Encoding& m_Out;
            std::size_t m_Start;
            Label m_Leave;
            bool m_Framed = false;
            // Whether the instruction being encoded is the block's last.
            bool m_Last = false;
        };
    }

    std::expected<Encoding, Failure> encode(x86::Assembler& assembler, const Lowering& lowering, const EncoderEnvironment& environment)
    {
        Encoding encoding;
        Encoder encoder(assembler, lowering, environment, encoding);
        if (std::optional<Failure> failure = encoder.run())
        {
            return std::unexpected(std::move(*failure));
        }
        return encoding;
    }
}
