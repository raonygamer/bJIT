#include "lower/amd64/Selector.hpp"

#include "bil/FlagIdiom.hpp"
#include "lift/i386/GuestLayout.hpp"
#include "lift/i386/StringIdiom.hpp"
#include "lift/i386/WideIdiom.hpp"
#include "lift/i386/X87Idiom.hpp"
#include "lower/amd64/StringForm.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;
        using bil::FlagIdiom;
        using bil::FlagMatch;
        using bil::Opcode;
        using bil::Operation;
        using bil::Type;
        namespace slots = lift::slots;

        constexpr std::uint32_t RegisterCount = 8;
        constexpr std::uint32_t Nothing = 0xFFFFFFFF;

        // The status flags, as a host instruction sets them, by slot.
        constexpr std::uint32_t StatusFlag[] = { slots::CF, slots::PF, slots::AF, slots::ZF, slots::SF, slots::OF };

        constexpr std::uint32_t bitOf(std::uint32_t slot)
        {
            return 1u << slot;
        }

        constexpr std::uint32_t AllStatus = bitOf(slots::CF) | bitOf(slots::PF) | bitOf(slots::AF) | bitOf(slots::ZF) | bitOf(slots::SF) | bitOf(slots::OF);

        // What values are computed in, where no guest register takes them. R12 is only
        // with identity addressing; with based, it is the guest's base.
        constexpr x86::Gp TemporaryRegister[] = { x86::r14, x86::r13, x86::r12 };

        bool isRegisterSlot(std::uint32_t slot)
        {
            return slot < RegisterCount;
        }

        bool isVectorSlot(std::uint32_t slot)
        {
            return slot >= slots::XMM && slot < slots::XMM + RegisterCount;
        }

        // Where translated code keeps a guest XMM register: in the host's.
        x86::Vec vectorRegister(std::uint32_t slot)
        {
            return x86::xmm(slot - slots::XMM);
        }

        struct VectorForm
        {
            Opcode Code;
            InstId Id;
        };

        // Single-precision operations on an XMM register's low lane, as the instruction that
        // computes them into the register, the lane its first operand.
        constexpr VectorForm ScalarFormTable[] = {
            { Opcode::FAdd, x86::Inst::kIdAddss },
            { Opcode::FSub, x86::Inst::kIdSubss },
            { Opcode::FMul, x86::Inst::kIdMulss },
            { Opcode::FDiv, x86::Inst::kIdDivss },
            { Opcode::FMin, x86::Inst::kIdMinss },
            { Opcode::FMax, x86::Inst::kIdMaxss },
            { Opcode::FSqrt, x86::Inst::kIdSqrtss },
            { Opcode::FRecip, x86::Inst::kIdRcpss },
            { Opcode::FRSqrt, x86::Inst::kIdRsqrtss },
        };

        // Operations on all of an XMM register, of single-precision lanes where they are
        // arithmetic.
        constexpr VectorForm PackedFormTable[] = {
            { Opcode::VAdd, x86::Inst::kIdAddps },
            { Opcode::VSub, x86::Inst::kIdSubps },
            { Opcode::VMul, x86::Inst::kIdMulps },
            { Opcode::VDiv, x86::Inst::kIdDivps },
            { Opcode::VMin, x86::Inst::kIdMinps },
            { Opcode::VMax, x86::Inst::kIdMaxps },
            { Opcode::VSqrt, x86::Inst::kIdSqrtps },
            { Opcode::VRecip, x86::Inst::kIdRcpps },
            { Opcode::VRSqrt, x86::Inst::kIdRsqrtps },
            { Opcode::VAnd, x86::Inst::kIdAndps },
            { Opcode::VOr, x86::Inst::kIdOrps },
            { Opcode::VXor, x86::Inst::kIdXorps },
            { Opcode::VAndNot, x86::Inst::kIdAndnps },
            { Opcode::VUnpackLow, x86::Inst::kIdUnpcklps },
            { Opcode::VUnpackHigh, x86::Inst::kIdUnpckhps },
        };

        bool isMMSlot(std::uint32_t slot)
        {
            return slot >= slots::MM && slot < slots::MM + RegisterCount;
        }

        // Where translated code keeps a guest MM register: in the host's, the x87's
        // physical register of its number, as the guest's x87 registers are.
        x86::Mm mmRegister(std::uint32_t slot)
        {
            return x86::mm(slot - slots::MM);
        }

        // An MMX instruction: the operation on the low quadwords of two vectors that the lifter
        // writes it as, in its lanes.
        struct MMXForm
        {
            Opcode Code;
            bil::LaneFormat Lanes;
            InstId Id;
        };

        using bil::LaneFormat;

        // dest operation= source, lane by lane, the result's low quadword.
        constexpr MMXForm MMXFormTable[] = {
            { Opcode::VAdd, LaneFormat::I8x16, x86::Inst::kIdPaddb },
            { Opcode::VAdd, LaneFormat::I16x8, x86::Inst::kIdPaddw },
            { Opcode::VAdd, LaneFormat::I32x4, x86::Inst::kIdPaddd },
            { Opcode::VAdd, LaneFormat::I64x2, x86::Inst::kIdPaddq },
            { Opcode::VAddSaturate, LaneFormat::I8x16, x86::Inst::kIdPaddsb },
            { Opcode::VAddSaturate, LaneFormat::I16x8, x86::Inst::kIdPaddsw },
            { Opcode::VAddSaturateUnsigned, LaneFormat::I8x16, x86::Inst::kIdPaddusb },
            { Opcode::VAddSaturateUnsigned, LaneFormat::I16x8, x86::Inst::kIdPaddusw },
            { Opcode::VSub, LaneFormat::I8x16, x86::Inst::kIdPsubb },
            { Opcode::VSub, LaneFormat::I16x8, x86::Inst::kIdPsubw },
            { Opcode::VSub, LaneFormat::I32x4, x86::Inst::kIdPsubd },
            { Opcode::VSub, LaneFormat::I64x2, x86::Inst::kIdPsubq },
            { Opcode::VSubSaturate, LaneFormat::I8x16, x86::Inst::kIdPsubsb },
            { Opcode::VSubSaturate, LaneFormat::I16x8, x86::Inst::kIdPsubsw },
            { Opcode::VSubSaturateUnsigned, LaneFormat::I8x16, x86::Inst::kIdPsubusb },
            { Opcode::VSubSaturateUnsigned, LaneFormat::I16x8, x86::Inst::kIdPsubusw },
            { Opcode::VMul, LaneFormat::I16x8, x86::Inst::kIdPmullw },
            { Opcode::VMulHigh, LaneFormat::I16x8, x86::Inst::kIdPmulhw },
            { Opcode::VMulHighUnsigned, LaneFormat::I16x8, x86::Inst::kIdPmulhuw },
            { Opcode::VMulAddPairs, LaneFormat::I16x8, x86::Inst::kIdPmaddwd },
            { Opcode::VSumAbsoluteDifferences, LaneFormat::I8x16, x86::Inst::kIdPsadbw },
            { Opcode::VAverageUnsigned, LaneFormat::I8x16, x86::Inst::kIdPavgb },
            { Opcode::VAverageUnsigned, LaneFormat::I16x8, x86::Inst::kIdPavgw },
            { Opcode::VMaxUnsigned, LaneFormat::I8x16, x86::Inst::kIdPmaxub },
            { Opcode::VMinUnsigned, LaneFormat::I8x16, x86::Inst::kIdPminub },
            { Opcode::VMax, LaneFormat::I16x8, x86::Inst::kIdPmaxsw },
            { Opcode::VMin, LaneFormat::I16x8, x86::Inst::kIdPminsw },
            { Opcode::VCmpEqual, LaneFormat::I8x16, x86::Inst::kIdPcmpeqb },
            { Opcode::VCmpEqual, LaneFormat::I16x8, x86::Inst::kIdPcmpeqw },
            { Opcode::VCmpEqual, LaneFormat::I32x4, x86::Inst::kIdPcmpeqd },
            { Opcode::VCmpGreater, LaneFormat::I8x16, x86::Inst::kIdPcmpgtb },
            { Opcode::VCmpGreater, LaneFormat::I16x8, x86::Inst::kIdPcmpgtw },
            { Opcode::VCmpGreater, LaneFormat::I32x4, x86::Inst::kIdPcmpgtd },
            { Opcode::VAnd, LaneFormat::I64x2, x86::Inst::kIdPand },
            { Opcode::VOr, LaneFormat::I64x2, x86::Inst::kIdPor },
            { Opcode::VXor, LaneFormat::I64x2, x86::Inst::kIdPxor },
            { Opcode::VAndNot, LaneFormat::I64x2, x86::Inst::kIdPandn },
            { Opcode::VUnpackLow, LaneFormat::I8x16, x86::Inst::kIdPunpcklbw },
            { Opcode::VUnpackLow, LaneFormat::I16x8, x86::Inst::kIdPunpcklwd },
            { Opcode::VUnpackLow, LaneFormat::I32x4, x86::Inst::kIdPunpckldq },
        };

        // PUNPCKH: the low quadwords' interleaving, its high quadword.
        constexpr MMXForm MMXHighTable[] = {
            { Opcode::VUnpackLow, LaneFormat::I8x16, x86::Inst::kIdPunpckhbw },
            { Opcode::VUnpackLow, LaneFormat::I16x8, x86::Inst::kIdPunpckhwd },
            { Opcode::VUnpackLow, LaneFormat::I32x4, x86::Inst::kIdPunpckhdq },
        };

        // PACKSSWB, PACKUSWB and PACKSSDW: dest then source in one vector, narrowed.
        constexpr MMXForm MMXPackTable[] = {
            { Opcode::VPackSigned, LaneFormat::I16x8, x86::Inst::kIdPacksswb },
            { Opcode::VPackUnsigned, LaneFormat::I16x8, x86::Inst::kIdPackuswb },
            { Opcode::VPackSigned, LaneFormat::I32x4, x86::Inst::kIdPackssdw },
        };

        // PSLL, PSRL and PSRA, by a constant or a quadword.
        constexpr MMXForm MMXShiftTable[] = {
            { Opcode::VShiftLeft, LaneFormat::I16x8, x86::Inst::kIdPsllw },
            { Opcode::VShiftLeft, LaneFormat::I32x4, x86::Inst::kIdPslld },
            { Opcode::VShiftLeft, LaneFormat::I64x2, x86::Inst::kIdPsllq },
            { Opcode::VShiftRight, LaneFormat::I16x8, x86::Inst::kIdPsrlw },
            { Opcode::VShiftRight, LaneFormat::I32x4, x86::Inst::kIdPsrld },
            { Opcode::VShiftRight, LaneFormat::I64x2, x86::Inst::kIdPsrlq },
            { Opcode::VShiftRightArithmetic, LaneFormat::I16x8, x86::Inst::kIdPsraw },
            { Opcode::VShiftRightArithmetic, LaneFormat::I32x4, x86::Inst::kIdPsrad },
        };

        template <std::size_t Count>
        InstId mmxFormOf(const MMXForm (&table)[Count], const Operation& operation)
        {
            for (const MMXForm& form : table)
            {
                if (form.Code == operation.Code && form.Lanes == static_cast<LaneFormat>(operation.Auxiliary))
                {
                    return form.Id;
                }
            }
            return x86::Inst::kIdNone;
        }

        // The operations of PackedFormTable whose lanes may be of any format.
        bool isBitwise(Opcode code)
        {
            return code == Opcode::VAnd || code == Opcode::VOr || code == Opcode::VXor || code == Opcode::VAndNot;
        }

        template <std::size_t Count>
        InstId formOf(const VectorForm (&table)[Count], Opcode code)
        {
            for (const VectorForm& form : table)
            {
                if (form.Code == code)
                {
                    return form.Id;
                }
            }
            return x86::Inst::kIdNone;
        }

        // An x87 instruction's host forms: on registers and real memory, popping after, and
        // on integer memory.
        struct X87Form
        {
            lift::X87Operation Operation;
            bool Reversed;
            InstId Id;
            InstId Popped;
            InstId Integer;
            InstId IntegerPopped;
        };

        constexpr X87Form X87FormTable[] = {
            { lift::X87Operation::Load, false, x86::Inst::kIdFld, x86::Inst::kIdNone, x86::Inst::kIdFild, x86::Inst::kIdNone },
            { lift::X87Operation::Store, false, x86::Inst::kIdFst, x86::Inst::kIdFstp, x86::Inst::kIdFist, x86::Inst::kIdFistp },
            { lift::X87Operation::StoreTruncated, false, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdFisttp },
            { lift::X87Operation::Add, false, x86::Inst::kIdFadd, x86::Inst::kIdFaddp, x86::Inst::kIdFiadd, x86::Inst::kIdNone },
            { lift::X87Operation::Subtract, false, x86::Inst::kIdFsub, x86::Inst::kIdFsubp, x86::Inst::kIdFisub, x86::Inst::kIdNone },
            { lift::X87Operation::Subtract, true, x86::Inst::kIdFsubr, x86::Inst::kIdFsubrp, x86::Inst::kIdFisubr, x86::Inst::kIdNone },
            { lift::X87Operation::Multiply, false, x86::Inst::kIdFmul, x86::Inst::kIdFmulp, x86::Inst::kIdFimul, x86::Inst::kIdNone },
            { lift::X87Operation::Divide, false, x86::Inst::kIdFdiv, x86::Inst::kIdFdivp, x86::Inst::kIdFidiv, x86::Inst::kIdNone },
            { lift::X87Operation::Divide, true, x86::Inst::kIdFdivr, x86::Inst::kIdFdivrp, x86::Inst::kIdFidivr, x86::Inst::kIdNone },
            // With exceptions masked, FCOM and FUCOM set C0 to C3 alike.
            { lift::X87Operation::Compare, false, x86::Inst::kIdFcom, x86::Inst::kIdFcomp, x86::Inst::kIdFicom, x86::Inst::kIdFicomp },
            { lift::X87Operation::Negate, false, x86::Inst::kIdFchs, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::Absolute, false, x86::Inst::kIdFabs, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::SquareRoot, false, x86::Inst::kIdFsqrt, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::Round, false, x86::Inst::kIdFrndint, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::Sine, false, x86::Inst::kIdFsin, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::Cosine, false, x86::Inst::kIdFcos, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::Exchange, false, x86::Inst::kIdFxch, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::StoreStatus, false, x86::Inst::kIdFnstsw, x86::Inst::kIdNone, x86::Inst::kIdFnstsw, x86::Inst::kIdNone },
            { lift::X87Operation::LoadControl, false, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdFldcw, x86::Inst::kIdNone },
            { lift::X87Operation::StoreControl, false, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdFnstcw, x86::Inst::kIdNone },
            { lift::X87Operation::IncrementTop, false, x86::Inst::kIdFincstp, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::DecrementTop, false, x86::Inst::kIdFdecstp, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::Free, false, x86::Inst::kIdFfree, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
            { lift::X87Operation::FreeAll, false, x86::Inst::kIdEmms, x86::Inst::kIdNone, x86::Inst::kIdNone, x86::Inst::kIdNone },
        };

        bool isArithmetic(lift::X87Operation operation)
        {
            return operation == lift::X87Operation::Add || operation == lift::X87Operation::Subtract || operation == lift::X87Operation::Multiply || operation == lift::X87Operation::Divide;
        }

        const X87Form* x87FormOf(const lift::X87Match& match)
        {
            for (const X87Form& form : X87FormTable)
            {
                if (form.Operation == match.Operation && form.Reversed == match.Reversed)
                {
                    return &form;
                }
            }
            return nullptr;
        }

        struct X87PlaceInfo
        {
            // Its size in memory, or zero; whether it is an integer there.
            std::uint32_t Size;
            bool Integer;
            // What pushes it, for the constants.
            InstId Load;
        };

        // By lift::X87Place.
        constexpr X87PlaceInfo X87PlaceTable[] = {
            { 0, false, x86::Inst::kIdNone },
            { 4, false, x86::Inst::kIdNone },
            { 8, false, x86::Inst::kIdNone },
            { 10, false, x86::Inst::kIdNone },
            { 2, true, x86::Inst::kIdNone },
            { 4, true, x86::Inst::kIdNone },
            { 8, true, x86::Inst::kIdNone },
            { 0, false, x86::Inst::kIdNone },
            { 0, false, x86::Inst::kIdFldz },
            { 0, false, x86::Inst::kIdFld1 },
            { 0, false, x86::Inst::kIdFldpi },
            { 0, false, x86::Inst::kIdFldl2e },
            { 0, false, x86::Inst::kIdFldl2t },
            { 0, false, x86::Inst::kIdFldlg2 },
            { 0, false, x86::Inst::kIdFldln2 },
        };

        bool isStatusSlot(std::uint32_t slot)
        {
            return (bitOf(slot) & AllStatus) != 0 && slot <= slots::OF;
        }

        // Where translated code keeps a guest register.
        x86::Gp pinned(std::uint32_t slot)
        {
            return slot == slots::ESP ? x86::r9 : x86::gpq(slot);
        }

        x86::Gp sized(const x86::Gp& reg, std::uint32_t width)
        {
            switch (width)
            {
            case 8:
                return reg.r8();
            case 16:
                return reg.r16();
            case 32:
                return reg.r32();
            default:
                return reg.r64();
            }
        }

        bool sameRegister(const Operand& operand, const x86::Gp& reg)
        {
            return operand.is_reg() && operand.as<x86::Gp>().id() == reg.id() && !operand.as<x86::Gp>().is_gp8_hi() && !reg.is_gp8_hi();
        }

        // The forms of host instructions that set the status flags as the lifter computes
        // them from their result.
        enum class Form : std::uint8_t
        {
            None,
            Add,
            AddCarry,
            Increment,
            Sub,
            SubBorrow,
            Decrement,
            And,
            Or,
            Xor,
            Negate,
            Multiply,
            ShiftLeft,
            ShiftRight,
            ShiftRightArithmetic,
            RotateLeft,
            RotateRight,
            // COMISS and UCOMISS: the flags only.
            CompareSingle
        };

        struct FormInfo
        {
            InstId Id;
            // Operands: 1 for unary, 2 for binary, 0 for a shift or rotate by Count.
            std::uint8_t Arity;
            bool Commutative;
        };

        constexpr FormInfo FormTable[] = {
            { x86::Inst::kIdNone, 0, false },
            { x86::Inst::kIdAdd, 2, true },
            { x86::Inst::kIdAdc, 2, true },
            { x86::Inst::kIdInc, 1, false },
            { x86::Inst::kIdSub, 2, false },
            { x86::Inst::kIdSbb, 2, false },
            { x86::Inst::kIdDec, 1, false },
            { x86::Inst::kIdAnd, 2, true },
            { x86::Inst::kIdOr, 2, true },
            { x86::Inst::kIdXor, 2, true },
            { x86::Inst::kIdNeg, 1, false },
            { x86::Inst::kIdImul, 2, true },
            { x86::Inst::kIdShl, 0, false },
            { x86::Inst::kIdShr, 0, false },
            { x86::Inst::kIdSar, 0, false },
            { x86::Inst::kIdRol, 0, false },
            { x86::Inst::kIdRor, 0, false },
            { x86::Inst::kIdUcomiss, 2, false },
        };

        const FormInfo& infoOf(Form form)
        {
            return FormTable[static_cast<std::size_t>(form)];
        }

        // The host instruction of each WideOperation, unsigned and signed.
        constexpr InstId WideFormTable[][2] = {
            { x86::Inst::kIdMul, x86::Inst::kIdImul },
            { x86::Inst::kIdDiv, x86::Inst::kIdIdiv },
        };

        // The status flags' group: the operation whose result they describe, the form of host
        // instruction that computes it and sets them, and what it computes from.
        struct Group
        {
            Form Kind = Form::None;
            std::uint32_t Root = 0;
            std::uint32_t Left = 0;
            std::uint32_t Right = 0;
            std::uint32_t Count = 0;
            // A shift or rotate by CL: the count, which leaves the flags as they were where
            // it is zero. Nothing for one by Count.
            std::uint32_t Counted = Nothing;
        };

        // Where a value already is: a temporary, or a guest register it was written to,
        // until that is written again.
        struct Location
        {
            enum class Kind : std::uint8_t
            {
                None,
                Temporary,
                Pinned
            };

            Kind Where = Kind::None;
            x86::Gp Register = {};
            std::uint32_t Slot = 0;
            std::uint32_t Version = 0;
        };

        // What a selected host instruction does with the guest's flags.
        enum class FlagEffect : std::uint8_t
        {
            None,
            Reads,
            Writes
        };

        struct Step
        {
            enum class Kind : std::uint8_t
            {
                Instruction,
                PreparePages,
                MarkPages
            };

            Kind What = Kind::Instruction;
            InstId Id = x86::Inst::kIdNone;
            std::array<Operand, 3> Operands{};
            std::uint32_t Count = 0;
            std::int32_t Size = 0;
        };

        struct Ending
        {
            Opcode Code = Opcode::Jump;
            x86::CondCode Condition = x86::CondCode::kE;
            Address Target = 0;
            Address Other = 0;
            std::uint64_t Immediate = 0;
            Address Source = 0;
        };

        // A guest address as a memory operand: what the access uses, the address for LEA
        // to compute for write marks, and whether it is the stack's, which is not marked.
        struct Memory
        {
            x86::Mem Access = {};
            x86::Mem Guest = {};
            bool Stack = false;
            // A temporary the access borrows, released after it.
            std::optional<x86::Gp> Borrowed = std::nullopt;
        };

        // Sums of up to two registers, one shifted, and a displacement.
        struct AddressForm
        {
            std::optional<x86::Gp> Base;
            std::optional<x86::Gp> Index;
            std::uint32_t Shift = 0;
            std::uint32_t Displacement = 0;
            bool Stack = false;

            // As LEA computes it, from 64-bit registers: the low 32 bits are the guest's
            // address, wrapped as the guest's.
            x86::Mem wide() const
            {
                const auto displacement = static_cast<std::int32_t>(Displacement);
                if (Base && Index)
                {
                    return x86::ptr(Base->r64(), Index->r64(), Shift, displacement);
                }
                if (Base)
                {
                    return x86::ptr(Base->r64(), displacement);
                }
                // Without a base, the displacement sign-extended, so that it encodes as the
                // 32 bits LEA keeps.
                const auto absolute = static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
                if (Index)
                {
                    return x86::ptr_abs(absolute, Index->r64(), Shift);
                }
                return x86::ptr_abs(absolute);
            }
        };

        // The destination a value is computed into.
        struct Target
        {
            x86::Gp Register = {};
            // The guest register slot it is, or Nothing for a temporary, and how many
            // setstates of it the write completes.
            std::uint32_t Slot = Nothing;
            std::uint32_t Version = 0;
        };

        class Selector
        {
        public:
            Selector(const bil::Block& block, bool based) :
                m_Block(block),
                m_Ops(block.Operations),
                m_Based(based)
            {
            }

            bool plan()
            {
                if (!analyze())
                {
                    return false;
                }
                for (m_At = 0; m_At < m_Ops.size(); m_At++)
                {
                    const Operation& operation = m_Ops[m_At];
                    if (bil::info(operation.Code).Terminator)
                    {
                        // MMX entered by an MMX instruction, and only by one.
                        if ((m_EntersMMX == 2) != m_SelectedMMX)
                        {
                            return false;
                        }
                        return end(operation);
                    }
                    if (m_Done[m_At] || m_Covered[m_At])
                    {
                        continue;
                    }
                    if (!statement(operation))
                    {
                        return false;
                    }
                }
                return false;
            }

            // MUL and IMUL into EDX:EAX, and DIV and IDIV of it, lifted whole, as the host's
            // one, which leaves the flags x86 leaves undefined as it does. A division's #DE
            // fault, which changes nothing, is the guest's through the fault handler.
            bool planWide(const lift::WideMatch& match)
            {
                if (!analyze())
                {
                    return false;
                }
                // The flags the multiply writes are the host instruction's, not a group's.
                m_Group = {};
                m_At = static_cast<std::uint32_t>(m_Ops.size() - 1);
                std::ranges::fill(m_Remaining, 0);
                Instruction selected;
                Operand source;
                if (match.Address == Nothing)
                {
                    source = pinned(match.Source).r32();
                }
                else
                {
                    const std::optional<Memory> memory = memoryOf(match.Address, 4);
                    if (!memory)
                    {
                        return false;
                    }
                    source = memory->Access;
                    if (memory->Borrowed)
                    {
                        selected.Released.push_back(*memory->Borrowed);
                    }
                }
                const InstId id = WideFormTable[static_cast<std::size_t>(match.Operation)][match.Signed];
                selected.Selected = instruction(id, { x86::edx, x86::eax, source });
                if (!finish(std::move(selected)))
                {
                    return false;
                }
                return end(m_Ops.back());
            }

            // An x87 instruction lifted whole, as the host's one: everything it does is that
            // instruction's.
            bool planX87(const lift::X87Match& match)
            {
                if (!analyze())
                {
                    return false;
                }
                const X87Form* form = x87FormOf(match);
                if (form == nullptr)
                {
                    return false;
                }
                m_At = static_cast<std::uint32_t>(m_Ops.size() - 1);
                std::ranges::fill(m_Remaining, 0);
                const X87PlaceInfo& place = X87PlaceTable[static_cast<std::size_t>(match.Place)];
                const bool pops = match.Pops != 0;
                InstId id = pops ? form->Popped : form->Id;
                Instruction selected;
                Step& step = selected.Selected;
                if (match.Operation == lift::X87Operation::LoadControl || match.Operation == lift::X87Operation::StoreControl || (match.Operation == lift::X87Operation::StoreStatus && match.Place != lift::X87Place::Accumulator))
                {
                    const std::optional<Memory> memory = memoryOf(match.Address, 2);
                    if (!memory)
                    {
                        return false;
                    }
                    step = instruction(form->Integer, { memory->Access });
                    if (match.Operation != lift::X87Operation::LoadControl)
                    {
                        selected.Stored = memory;
                        selected.StoredSize = 2;
                    }
                    if (memory->Borrowed)
                    {
                        selected.Released.push_back(*memory->Borrowed);
                    }
                }
                else if (match.Operation == lift::X87Operation::StoreStatus)
                {
                    step = instruction(id, { x86::ax });
                }
                else if (place.Size != 0)
                {
                    const std::optional<Memory> memory = memoryOf(match.Address, place.Size);
                    if (!memory)
                    {
                        return false;
                    }
                    if (place.Integer)
                    {
                        id = pops ? form->IntegerPopped : form->Integer;
                    }
                    step = instruction(id, { memory->Access });
                    if (match.Operation == lift::X87Operation::Store || match.Operation == lift::X87Operation::StoreTruncated)
                    {
                        selected.Stored = memory;
                        selected.StoredSize = static_cast<std::int32_t>(place.Size);
                    }
                    if (memory->Borrowed)
                    {
                        selected.Released.push_back(*memory->Borrowed);
                    }
                }
                else if (place.Load != x86::Inst::kIdNone)
                {
                    // The FLD constants, and FTST against zero.
                    const bool test = match.Operation == lift::X87Operation::Compare;
                    if (match.Operation != lift::X87Operation::Load && (!test || match.Place != lift::X87Place::Zero))
                    {
                        return false;
                    }
                    step = instruction(test ? x86::Inst::kIdFtst : place.Load, {});
                }
                else if (match.Operation == lift::X87Operation::Compare && match.Pops == 2)
                {
                    step = instruction(x86::Inst::kIdFcompp, {});
                }
                else if (match.Operation == lift::X87Operation::Load || match.Operation == lift::X87Operation::Store || match.Operation == lift::X87Operation::Exchange || match.Operation == lift::X87Operation::Compare || match.Operation == lift::X87Operation::Free)
                {
                    step = instruction(id, { x86::st(match.Index) });
                }
                else if (isArithmetic(match.Operation))
                {
                    // Arithmetic between ST(0) and ST(i): into ST(0), or into ST(i).
                    if (pops)
                    {
                        step = instruction(id, { x86::st(match.Target) });
                    }
                    else if (match.Target == 0)
                    {
                        step = instruction(id, { x86::st0, x86::st(match.Index) });
                    }
                    else
                    {
                        step = instruction(id, { x86::st(match.Target), x86::st0 });
                    }
                }
                else
                {
                    step = instruction(id, {});
                }
                if (step.Id == x86::Inst::kIdNone)
                {
                    return false;
                }
                if (!finish(std::move(selected)))
                {
                    return false;
                }
                return end(m_Ops.back());
            }

            Outcome emit(Translation& translation, Address next, bool continues) const
            {
                x86::Assembler& a = translation.assembler();
                for (const Step& step : m_Steps)
                {
                    switch (step.What)
                    {
                    case Step::Kind::Instruction:
                        a.emit_op_array(step.Id, step.Operands.data(), step.Count);
                        break;
                    case Step::Kind::PreparePages:
                        translation.preparePages(step.Operands[0].as<x86::Mem>(), step.Size);
                        break;
                    case Step::Kind::MarkPages:
                        translation.markPages(step.Size);
                        break;
                    }
                }
                switch (m_Ending.Code)
                {
                case Opcode::Jump:
                    if (continues && m_Ending.Target == next)
                    {
                        return Outcome::Continue;
                    }
                    translation.jump(m_Ending.Target);
                    return Outcome::EndBlock;
                case Opcode::Branch:
                    translation.branch(m_Ending.Condition, m_Ending.Target, m_Ending.Other);
                    return Outcome::EndBlock;
                case Opcode::Exit:
                    translation.exit(m_Ending.Target);
                    return Outcome::EndBlock;
                case Opcode::Indirect:
                    translation.indirect();
                    return Outcome::EndBlock;
                case Opcode::Call:
                    translation.call(m_Ending.Target, m_Ending.Other);
                    return Outcome::Continue;
                case Opcode::CallIndirect:
                    translation.call(std::nullopt, m_Ending.Other);
                    return Outcome::Continue;
                case Opcode::Return:
                    translation.returnTo();
                    return Outcome::EndBlock;
                default:
                    translation.stop(static_cast<StopReason>(m_Ending.Immediate), m_Ending.Source);
                    return Outcome::EndBlock;
                }
            }

        private:
            // Analysis.

            bool analyze()
            {
                const std::size_t count = m_Ops.size();
                m_Remaining.assign(count, 0);
                m_Location.assign(count, {});
                m_ReadVersion.assign(count, 0);
                m_WriteVersion.assign(count, 0);
                m_Done.assign(count, false);
                m_Covered.assign(count, false);
                std::array<std::uint32_t, RegisterCount> version{};
                for (std::uint32_t i = 0; i < count; i++)
                {
                    const Operation& operation = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                    if (operation.Code == Opcode::GetState && isRegisterSlot(slot))
                    {
                        m_ReadVersion[i] = version[slot];
                    }
                    else if (operation.Code == Opcode::SetState && isRegisterSlot(slot))
                    {
                        m_WriteVersion[i] = ++version[slot];
                    }
                }
                if (!group())
                {
                    return false;
                }
                std::vector<bool> live(count, false);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    live[i] = !m_Covered[i] && effectful(m_Ops[i]);
                }
                if (m_Group.Kind != Form::None)
                {
                    live[m_Group.Root] = true;
                }
                for (std::uint32_t i = static_cast<std::uint32_t>(count); i-- > 0;)
                {
                    if (!live[i])
                    {
                        continue;
                    }
                    const Operation& operation = m_Ops[i];
                    for (std::uint32_t operand = 0; operand < bil::info(operation.Code).OperandCount; operand++)
                    {
                        live[operation.Operands[operand]] = true;
                        m_Remaining[operation.Operands[operand]]++;
                    }
                }
                return true;
            }

            static bool effectful(const Operation& operation)
            {
                switch (operation.Code)
                {
                case Opcode::SetState:
                case Opcode::SetStateAt:
                case Opcode::Store:
                case Opcode::AtomicRMW:
                case Opcode::CmpXchg:
                case Opcode::FaultIf:
                case Opcode::ExitIf:
                case Opcode::Fence:
                case Opcode::Barrier:
                    return true;
                default:
                    return bil::info(operation.Code).Terminator;
                }
            }

            // The status flags the instruction writes, and the form of host instruction that
            // sets them all as it does. Without one, they are left to statement.
            bool group()
            {
                std::array<std::uint32_t, slots::OF + 1> written;
                written.fill(Nothing);
                std::array<std::uint32_t, slots::OF + 1> setter;
                std::uint32_t mask = 0;
                for (std::uint32_t i = 0; i < m_Ops.size(); i++)
                {
                    const Operation& operation = m_Ops[i];
                    const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                    if (operation.Code == Opcode::SetState && isStatusSlot(slot))
                    {
                        written[slot] = operation.Operands[0];
                        setter[slot] = i;
                        mask |= bitOf(slot);
                    }
                }
                if (mask == 0)
                {
                    return true;
                }
                if (groupCompare(written, setter, mask))
                {
                    return true;
                }
                const std::uint32_t counted = unwrapCounted(written);
                std::uint32_t root = Nothing;
                if ((mask & bitOf(slots::ZF)) != 0)
                {
                    const FlagMatch zero = bil::matchFlag(m_Block, written[slots::ZF]);
                    if (zero.Idiom == FlagIdiom::Zero)
                    {
                        root = zero.Root;
                    }
                }
                else if ((mask & bitOf(slots::CF)) != 0)
                {
                    // IMUL's truncated product, or a rotate's bit 0 or top bit.
                    const FlagMatch carry = bil::matchFlag(m_Block, written[slots::CF]);
                    const bool rotated = carry.Idiom == FlagIdiom::Bit && isRotate(opOf(carry.Root).Code);
                    if (carry.Idiom == FlagIdiom::Truncated || rotated)
                    {
                        root = carry.Root;
                    }
                }
                if (root == Nothing)
                {
                    return true;
                }
                Group candidate;
                candidate.Counted = counted;
                std::uint32_t defined = 0;
                std::uint32_t undefined = 0;
                if (!classify(root, written, mask, candidate, defined, undefined))
                {
                    return true;
                }
                // The host instruction must write what the lifter writes, and nothing the
                // guest instruction leaves alone.
                for (const std::uint32_t slot : StatusFlag)
                {
                    const bool writes = (mask & bitOf(slot)) != 0;
                    if ((defined & bitOf(slot)) != 0 && !writes)
                    {
                        return true;
                    }
                    if (((defined | undefined) & bitOf(slot)) == 0 && writes)
                    {
                        return true;
                    }
                }
                m_Group = candidate;
                for (const std::uint32_t slot : StatusFlag)
                {
                    if ((mask & bitOf(slot)) != 0)
                    {
                        m_Covered[setter[slot]] = true;
                    }
                }
                return true;
            }

            // The flags as COMISS and UCOMISS set them from two singles: ZF, PF and CF 111
            // unordered, 100 equal, 001 less; OF, SF and AF clear. UCOMISS, which signals
            // nothing for a quiet NaN, is the host's form of both.
            bool groupCompare(const std::array<std::uint32_t, slots::OF + 1>& written, const std::array<std::uint32_t, slots::OF + 1>& setter, std::uint32_t mask)
            {
                if (mask != AllStatus)
                {
                    return false;
                }
                const std::uint32_t unordered = written[slots::PF];
                const Operation& compare = opOf(unordered);
                if (compare.Code != Opcode::FCmpUnordered || opOf(compare.Operands[0]).DataType != Type::F32)
                {
                    return false;
                }
                const std::uint32_t left = compare.Operands[0];
                const std::uint32_t right = compare.Operands[1];
                const auto orUnordered = [&](std::uint32_t flag, Opcode code)
                {
                    const Operation& either = opOf(flag);
                    if (either.Code != Opcode::Or || either.Operands[1] != unordered)
                    {
                        return false;
                    }
                    const Operation& test = opOf(either.Operands[0]);
                    return test.Code == code && test.Operands[0] == left && test.Operands[1] == right;
                };
                const bool clear = isConstant(written[slots::OF], 0) && isConstant(written[slots::SF], 0) && isConstant(written[slots::AF], 0);
                if (!clear || !orUnordered(written[slots::ZF], Opcode::FCmpEqual) || !orUnordered(written[slots::CF], Opcode::FCmpLess))
                {
                    return false;
                }
                m_Group = { .Kind = Form::CompareSingle, .Root = unordered, .Left = left, .Right = right };
                for (const std::uint32_t slot : StatusFlag)
                {
                    m_Covered[setter[slot]] = true;
                }
                return true;
            }

            // A shift or rotate by CL writes each flag as select(count == 0, the flag, what it
            // computes): where every flag written is, the count, and the flags what they
            // compute; Nothing, with the flags as they are, where they are not.
            std::uint32_t unwrapCounted(std::array<std::uint32_t, slots::OF + 1>& written) const
            {
                std::uint32_t count = Nothing;
                std::array<std::uint32_t, slots::OF + 1> computed = written;
                for (const std::uint32_t slot : StatusFlag)
                {
                    if (written[slot] == Nothing)
                    {
                        continue;
                    }
                    const Operation& select = opOf(written[slot]);
                    if (select.Code != Opcode::Select)
                    {
                        return Nothing;
                    }
                    const Operation& zero = opOf(select.Operands[0]);
                    const Operation& kept = opOf(select.Operands[1]);
                    if (zero.Code != Opcode::Equal || !isConstant(zero.Operands[1], 0) || kept.Code != Opcode::GetState || kept.Immediate != slot || m_ReadVersion[select.Operands[1]] != 0)
                    {
                        return Nothing;
                    }
                    if (count != Nothing && zero.Operands[0] != count)
                    {
                        return Nothing;
                    }
                    count = zero.Operands[0];
                    computed[slot] = select.Operands[2];
                }
                if (count == Nothing || !isCountInCL(count))
                {
                    return Nothing;
                }
                written = computed;
                return count;
            }

            // CL masked to five bits, as the instruction found it.
            bool isCountInCL(std::uint32_t count) const
            {
                const Operation& masked = opOf(count);
                if (masked.Code != Opcode::And || masked.DataType != Type::I32 || !isConstant(masked.Operands[1], 31))
                {
                    return false;
                }
                const Operation& extended = opOf(masked.Operands[0]);
                if (extended.Code != Opcode::ZeroExtend)
                {
                    return false;
                }
                const Operation& low = opOf(extended.Operands[0]);
                if (low.Code != Opcode::Extract || low.Immediate != 0 || low.Auxiliary != 8)
                {
                    return false;
                }
                const std::uint32_t read = low.Operands[0];
                return opOf(read).Code == Opcode::GetState && opOf(read).Immediate == slots::ECX && m_ReadVersion[read] == 0;
            }

            const Operation& opOf(std::uint32_t value) const
            {
                return m_Ops[value];
            }

            bool isConstant(std::uint32_t value, std::uint64_t constant) const
            {
                return bil::isConstant(m_Block, value, constant);
            }

            // Whether flag, a value the lifter wrote a flag with, is ZF, SF or PF of root.
            bool isResultFlag(std::uint32_t slot, std::uint32_t flag, std::uint32_t root) const
            {
                if (flag == Nothing)
                {
                    return false;
                }
                const FlagMatch match = bil::matchFlag(m_Block, flag);
                switch (slot)
                {
                case slots::ZF:
                    return match.Idiom == FlagIdiom::Zero && match.Root == root;
                case slots::SF:
                    return match.Idiom == FlagIdiom::Bit && match.Root == root && match.Index == bil::bitWidth(opOf(root).DataType) - 1;
                default: {
                    // Parity is of the low byte, which an 8-bit result truncated from a wider
                    // one shares with it.
                    const Operation& result = opOf(root);
                    const bool truncated = result.Code == Opcode::Truncate && result.DataType == Type::I8 && match.Root == result.Operands[0];
                    return match.Idiom == FlagIdiom::Parity && (match.Root == root || truncated);
                }
                }
            }

            static bool isCarryOf(const FlagMatch& match, FlagIdiom idiom, Opcode code, std::uint32_t left, std::uint32_t right)
            {
                return match.Idiom == idiom && match.Code == code && match.Left == left && match.Right == right;
            }

            bool classify(std::uint32_t root, const std::array<std::uint32_t, slots::OF + 1>& written, std::uint32_t mask, Group& group, std::uint32_t& defined, std::uint32_t& undefined) const
            {
                const Operation& operation = opOf(root);
                const std::uint32_t width = bil::bitWidth(operation.DataType);
                if (width != 8 && width != 16 && width != 32)
                {
                    return false;
                }
                const auto flagOf = [&](std::uint32_t slot)
                {
                    return written[slot] == Nothing ? FlagMatch{} : bil::matchFlag(m_Block, written[slot]);
                };
                const auto results = [&]
                {
                    return isResultFlag(slots::ZF, written[slots::ZF], root) && isResultFlag(slots::SF, written[slots::SF], root) && isResultFlag(slots::PF, written[slots::PF], root);
                };
                group.Root = root;
                switch (operation.Code)
                {
                case Opcode::Add:
                case Opcode::Sub: {
                    const bool adds = operation.Code == Opcode::Add;
                    const Opcode carryCode = adds ? Opcode::AddCarry : Opcode::SubBorrow;
                    const Opcode overflowCode = adds ? Opcode::AddOverflow : Opcode::SubOverflow;
                    std::uint32_t left = operation.Operands[0];
                    std::uint32_t right = operation.Operands[1];
                    std::uint32_t carryIn = Nothing;
                    // ADC and SBB: (left operation right) operation zext(CF).
                    const Operation& outer = opOf(right);
                    if (outer.Code == Opcode::ZeroExtend && opOf(outer.Operands[0]).Code == Opcode::GetState && opOf(outer.Operands[0]).Immediate == slots::CF && opOf(left).Code == operation.Code)
                    {
                        carryIn = outer.Operands[0];
                        right = opOf(left).Operands[1];
                        left = opOf(left).Operands[0];
                    }
                    const FlagMatch overflow = flagOf(slots::OF);
                    const FlagMatch adjust = flagOf(slots::AF);
                    const bool carryInMatches = carryIn == Nothing ? isConstant(overflow.Carry, 0) : overflow.Carry == carryIn;
                    if (!isCarryOf(overflow, FlagIdiom::Overflow, overflowCode, left, right) || !carryInMatches)
                    {
                        return false;
                    }
                    if (adjust.Idiom != FlagIdiom::Adjust || adjust.Left != left || adjust.Right != right || adjust.Root != root || !results())
                    {
                        return false;
                    }
                    group.Left = left;
                    group.Right = right;
                    if ((mask & bitOf(slots::CF)) == 0)
                    {
                        // INC and DEC keep CF.
                        if (carryIn != Nothing || !isConstant(right, 1))
                        {
                            return false;
                        }
                        group.Kind = adds ? Form::Increment : Form::Decrement;
                        defined = AllStatus & ~bitOf(slots::CF);
                        return true;
                    }
                    const FlagMatch carry = flagOf(slots::CF);
                    const bool carryMatches = carryIn == Nothing ? isConstant(carry.Carry, 0) : carry.Carry == carryIn;
                    if (!isCarryOf(carry, FlagIdiom::Carry, carryCode, left, right) || !carryMatches)
                    {
                        return false;
                    }
                    if (carryIn != Nothing)
                    {
                        group.Kind = adds ? Form::AddCarry : Form::SubBorrow;
                    }
                    else
                    {
                        group.Kind = adds ? Form::Add : Form::Sub;
                    }
                    defined = AllStatus;
                    return true;
                }
                case Opcode::And:
                case Opcode::Or:
                case Opcode::Xor: {
                    const FlagMatch carry = flagOf(slots::CF);
                    const FlagMatch overflow = flagOf(slots::OF);
                    if (carry.Idiom != FlagIdiom::Constant || carry.Index != 0 || overflow.Idiom != FlagIdiom::Constant || overflow.Index != 0 || !results())
                    {
                        return false;
                    }
                    group.Left = operation.Operands[0];
                    group.Right = operation.Operands[1];
                    if (operation.Code == Opcode::And)
                    {
                        group.Kind = Form::And;
                    }
                    else
                    {
                        group.Kind = operation.Code == Opcode::Or ? Form::Or : Form::Xor;
                    }
                    defined = AllStatus & ~bitOf(slots::AF);
                    undefined = bitOf(slots::AF);
                    return true;
                }
                case Opcode::Neg: {
                    const std::uint32_t value = operation.Operands[0];
                    const FlagMatch carry = flagOf(slots::CF);
                    const FlagMatch overflow = flagOf(slots::OF);
                    const FlagMatch adjust = flagOf(slots::AF);
                    const bool carries = carry.Idiom == FlagIdiom::NonZero && carry.Root == value;
                    const bool overflows = overflow.Idiom == FlagIdiom::Overflow && overflow.Code == Opcode::SubOverflow && isConstant(overflow.Left, 0) && overflow.Right == value && isConstant(overflow.Carry, 0);
                    const bool adjusts = adjust.Idiom == FlagIdiom::Adjust && isConstant(adjust.Left, 0) && adjust.Right == value && adjust.Root == root;
                    if (!carries || !overflows || !adjusts || !results())
                    {
                        return false;
                    }
                    group.Kind = Form::Negate;
                    group.Left = value;
                    defined = AllStatus;
                    return true;
                }
                case Opcode::Truncate:
                    return classifyTruncated(root, written, group, defined, undefined);
                case Opcode::RotateLeft:
                case Opcode::RotateRight:
                    return classifyRotate(root, written, group, defined, undefined);
                default:
                    return false;
                }
            }

            static bool isRotate(Opcode code)
            {
                return code == Opcode::RotateLeft || code == Opcode::RotateRight;
            }

            // ROL and ROR by a constant: CF is bit 0 of the result for ROL, its top bit for
            // ROR; OF, defined for a count of one, the top bit xor CF for ROL and the top two
            // bits' difference for ROR. They write no other flag.
            bool classifyRotate(std::uint32_t root, const std::array<std::uint32_t, slots::OF + 1>& written, Group& group, std::uint32_t& defined, std::uint32_t& undefined) const
            {
                const Operation& operation = opOf(root);
                const std::uint32_t width = bil::bitWidth(operation.DataType);
                const bool left = operation.Code == Opcode::RotateLeft;
                // The count, truncated to the width when it is narrower than 32 bits.
                std::uint32_t count = operation.Operands[1];
                if (opOf(count).Code == Opcode::Truncate)
                {
                    count = opOf(count).Operands[0];
                }
                const Operation& countOperation = opOf(count);
                const bool byCL = group.Counted != Nothing;
                if (written[slots::CF] == Nothing || written[slots::OF] == Nothing)
                {
                    return false;
                }
                if ((byCL && count != group.Counted) || (!byCL && (countOperation.Code != Opcode::Const || countOperation.Immediate == 0)))
                {
                    return false;
                }
                const std::uint32_t carryBit = left ? 0 : width - 1;
                const auto isBitOf = [&](std::uint32_t value, std::uint32_t index)
                {
                    const FlagMatch match = bil::matchFlag(m_Block, value);
                    return match.Idiom == FlagIdiom::Bit && match.Root == root && match.Index == index;
                };
                if (!isBitOf(written[slots::CF], carryBit))
                {
                    return false;
                }
                group.Kind = left ? Form::RotateLeft : Form::RotateRight;
                group.Left = operation.Operands[0];
                group.Count = byCL ? 0 : static_cast<std::uint32_t>(countOperation.Immediate);
                defined = bitOf(slots::CF);
                if (byCL || group.Count != 1)
                {
                    undefined = bitOf(slots::OF);
                    return true;
                }
                const FlagMatch overflow = bil::matchFlag(m_Block, written[slots::OF]);
                if (overflow.Idiom != FlagIdiom::Difference)
                {
                    return false;
                }
                const bool overflows = left ? isBitOf(overflow.Left, width - 1) && overflow.Right == written[slots::CF] : overflow.Left == written[slots::CF] && isBitOf(overflow.Right, width - 2);
                if (!overflows)
                {
                    return false;
                }
                defined |= bitOf(slots::OF);
                return true;
            }

            // IMUL's low half, and shifts by a constant, which the lifter computes wider.
            bool classifyTruncated(std::uint32_t root, const std::array<std::uint32_t, slots::OF + 1>& written, Group& group, std::uint32_t& defined, std::uint32_t& undefined) const
            {
                const Operation& operation = opOf(root);
                const std::uint32_t width = bil::bitWidth(operation.DataType);
                const std::uint32_t wide = operation.Operands[0];
                const Operation& inner = opOf(wide);
                const auto flagOf = [&](std::uint32_t slot)
                {
                    return written[slot] == Nothing ? FlagMatch{} : bil::matchFlag(m_Block, written[slot]);
                };
                if (inner.Code == Opcode::Mul && width != 8)
                {
                    const Operation& left = opOf(inner.Operands[0]);
                    const Operation& right = opOf(inner.Operands[1]);
                    const FlagMatch carry = flagOf(slots::CF);
                    if (left.Code != Opcode::SignExtend || right.Code != Opcode::SignExtend || carry.Idiom != FlagIdiom::Truncated || carry.Root != root || carry.Wide != wide || written[slots::OF] != written[slots::CF])
                    {
                        return false;
                    }
                    group.Kind = Form::Multiply;
                    group.Left = left.Operands[0];
                    group.Right = right.Operands[0];
                    defined = bitOf(slots::CF) | bitOf(slots::OF);
                    undefined = AllStatus & ~defined;
                    return true;
                }
                if (!isResultFlag(slots::ZF, written[slots::ZF], root) || !isResultFlag(slots::SF, written[slots::SF], root) || !isResultFlag(slots::PF, written[slots::PF], root))
                {
                    return false;
                }
                const FlagMatch carry = flagOf(slots::CF);
                const FlagMatch overflow = flagOf(slots::OF);
                std::uint32_t value = Nothing;
                std::uint32_t count = Nothing;
                bool overflows = false;
                if (inner.Code == Opcode::ShiftLeft)
                {
                    // trunc(shl(zext(v), zext(c))): CF is bit width of it, OF SF ^ CF.
                    const Operation& extended = opOf(inner.Operands[0]);
                    const Operation& counted = opOf(inner.Operands[1]);
                    if (extended.Code != Opcode::ZeroExtend || counted.Code != Opcode::ZeroExtend || carry.Idiom != FlagIdiom::Bit || carry.Root != wide || carry.Index != width)
                    {
                        return false;
                    }
                    value = extended.Operands[0];
                    count = counted.Operands[0];
                    group.Kind = Form::ShiftLeft;
                    const FlagMatch top = bil::matchFlag(m_Block, overflow.Left);
                    overflows = overflow.Idiom == FlagIdiom::Difference && overflow.Right == written[slots::CF] && top.Idiom == FlagIdiom::Bit && top.Root == root && top.Index == width - 1;
                }
                else if ((inner.Code == Opcode::ShiftRight || inner.Code == Opcode::ShiftRightArithmetic) && isConstant(inner.Operands[1], 1))
                {
                    // trunc(shr(shifted, 1)), shifted = shr(shl(ext(v), 1), zext(c)): CF is
                    // bit 0 of shifted; OF the top of v, or clear for SAR.
                    const bool arithmetic = inner.Code == Opcode::ShiftRightArithmetic;
                    const std::uint32_t shifted = inner.Operands[0];
                    const Operation& shift = opOf(shifted);
                    if (shift.Code != inner.Code || carry.Idiom != FlagIdiom::Bit || carry.Root != shifted || carry.Index != 0)
                    {
                        return false;
                    }
                    const Operation& doubled = opOf(shift.Operands[0]);
                    const Operation& counted = opOf(shift.Operands[1]);
                    const Opcode extension = arithmetic ? Opcode::SignExtend : Opcode::ZeroExtend;
                    if (doubled.Code != Opcode::ShiftLeft || !isConstant(doubled.Operands[1], 1) || opOf(doubled.Operands[0]).Code != extension || counted.Code != Opcode::ZeroExtend)
                    {
                        return false;
                    }
                    value = opOf(doubled.Operands[0]).Operands[0];
                    count = counted.Operands[0];
                    group.Kind = arithmetic ? Form::ShiftRightArithmetic : Form::ShiftRight;
                    if (arithmetic)
                    {
                        overflows = overflow.Idiom == FlagIdiom::Constant && overflow.Index == 0;
                    }
                    else
                    {
                        overflows = overflow.Idiom == FlagIdiom::Bit && overflow.Root == value && overflow.Index == width - 1;
                    }
                }
                else
                {
                    return false;
                }
                group.Left = value;
                if (group.Counted != Nothing)
                {
                    // By CL: OF is defined for a count of one only, which CL may not be.
                    defined = bitOf(slots::CF) | bitOf(slots::PF) | bitOf(slots::ZF) | bitOf(slots::SF);
                    undefined = bitOf(slots::AF) | bitOf(slots::OF);
                    return count == group.Counted;
                }
                const Operation& countOperation = opOf(count);
                if (countOperation.Code != Opcode::Const || countOperation.Immediate == 0)
                {
                    return false;
                }
                group.Count = static_cast<std::uint32_t>(countOperation.Immediate);
                // OF is defined for a count of one only, AF never.
                defined = bitOf(slots::CF) | bitOf(slots::PF) | bitOf(slots::ZF) | bitOf(slots::SF);
                undefined = bitOf(slots::AF);
                if (group.Count == 1)
                {
                    if (!overflows)
                    {
                        return false;
                    }
                    defined |= bitOf(slots::OF);
                }
                else
                {
                    undefined |= bitOf(slots::OF);
                }
                return true;
            }

            // Values.

            bool held(std::uint32_t value) const
            {
                const Location& location = m_Location[value];
                switch (location.Where)
                {
                case Location::Kind::Temporary:
                    return true;
                case Location::Kind::Pinned:
                    return m_Version[location.Slot] == location.Version;
                default:
                    return false;
                }
            }

            x86::Gp heldRegister(std::uint32_t value) const
            {
                const Location& location = m_Location[value];
                return location.Where == Location::Kind::Temporary ? location.Register : pinned(location.Slot);
            }

            // Whether value is a getstate of a guest register that still holds what it read.
            bool isCurrent(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                return operation.Code == Opcode::GetState && isRegisterSlot(slot) && m_ReadVersion[value] == m_Version[slot];
            }

            // The register value is in, at width, without computing anything.
            std::optional<x86::Gp> registerOf(std::uint32_t value, std::uint32_t width) const
            {
                if (held(value))
                {
                    return sized(heldRegister(value), width);
                }
                const Operation& operation = opOf(value);
                if (isCurrent(value))
                {
                    return sized(pinned(static_cast<std::uint32_t>(operation.Immediate)), width);
                }
                if (operation.Code == Opcode::Extract && operation.Immediate == 0 && operation.Auxiliary >= width && opOf(operation.Operands[0]).DataType == Type::I32)
                {
                    return registerOf(operation.Operands[0], width);
                }
                if (operation.Code == Opcode::Extract && operation.Immediate == 8 && operation.Auxiliary == 8 && width == 8 && isCurrent(operation.Operands[0]) && opOf(operation.Operands[0]).Immediate < 4)
                {
                    return x86::gpb_hi(static_cast<std::uint32_t>(opOf(operation.Operands[0]).Immediate));
                }
                if (operation.Code == Opcode::Truncate && bil::bitWidth(opOf(operation.Operands[0]).DataType) <= 32)
                {
                    return registerOf(operation.Operands[0], width);
                }
                return std::nullopt;
            }

            static Imm immediateOf(std::uint64_t value, std::uint32_t width)
            {
                switch (width)
                {
                case 8:
                    return Imm(static_cast<std::int8_t>(value));
                case 16:
                    return Imm(static_cast<std::int16_t>(value));
                default:
                    return Imm(static_cast<std::int32_t>(value));
                }
            }

            // value as an operand of width bits: an immediate, a register or memory where
            // allowed, or else computed into a temporary.
            std::optional<Operand> operandOf(std::uint32_t value, std::uint32_t width, bool immediate, bool memory)
            {
                const Operation& operation = opOf(value);
                if (operation.DataType == Type::I1)
                {
                    return std::nullopt;
                }
                if (immediate && operation.Code == Opcode::Const)
                {
                    return immediateOf(operation.Immediate, width);
                }
                if (const std::optional<x86::Gp> reg = registerOf(value, width))
                {
                    return *reg;
                }
                if (memory && operation.Code == Opcode::Load && m_Remaining[value] == 1 && bil::bitWidth(operation.DataType) == width)
                {
                    const std::optional<Memory> place = memoryOf(operation.Operands[0], width / 8);
                    if (!place)
                    {
                        return std::nullopt;
                    }
                    if (place->Borrowed)
                    {
                        m_Lent.push_back({ m_Depth, *place->Borrowed });
                    }
                    return place->Access;
                }
                const std::optional<x86::Gp> reg = materialize(value);
                if (!reg)
                {
                    return std::nullopt;
                }
                return sized(*reg, width);
            }

            // Temporaries.

            std::optional<x86::Gp> allocate(bool returnRegister = false)
            {
                const std::uint32_t available = m_Based ? 2 : 3;
                for (std::uint32_t i = 0; i < available; i++)
                {
                    if ((m_Busy & (1u << i)) == 0)
                    {
                        m_Busy |= 1u << i;
                        return TemporaryRegister[i];
                    }
                    if (returnRegister)
                    {
                        // R14 only.
                        break;
                    }
                }
                if (returnRegister)
                {
                    return allocate(false);
                }
                return std::nullopt;
            }

            void release(const x86::Gp& reg)
            {
                for (std::uint32_t i = 0; i < 3; i++)
                {
                    if (TemporaryRegister[i].id() == reg.id())
                    {
                        m_Busy &= ~(1u << i);
                    }
                }
            }

            // The address registers memory operands chosen at this depth borrow, for the
            // instruction that uses them to release.
            std::vector<x86::Gp> lent()
            {
                std::vector<x86::Gp> taken;
                std::erase_if(m_Lent, [&](const std::pair<std::uint32_t, x86::Gp>& entry)
                {
                    if (entry.first != m_Depth)
                    {
                        return false;
                    }
                    taken.push_back(entry.second);
                    return true;
                });
                return taken;
            }

            // Selected instructions.

            // One use of value is done with; where it was the last, a temporary it is in is
            // released, and a value computed in place of its use has used its operands.
            void consume(std::uint32_t value, std::vector<x86::Gp>& released)
            {
                if (m_Remaining[value] == 0)
                {
                    return;
                }
                if (--m_Remaining[value] != 0)
                {
                    return;
                }
                const Location& location = m_Location[value];
                if (location.Where == Location::Kind::Temporary)
                {
                    released.push_back(location.Register);
                    return;
                }
                if (held(value))
                {
                    return;
                }
                const Operation& operation = opOf(value);
                for (std::uint32_t operand = 0; operand < bil::info(operation.Code).OperandCount; operand++)
                {
                    consume(operation.Operands[operand], released);
                }
            }

            struct Instruction
            {
                Step Selected = {};
                // The guest register it writes, or Nothing, and how many setstates of it that
                // completes.
                std::uint32_t Writes = Nothing;
                std::uint32_t Version = 0;
                FlagEffect Flags = FlagEffect::None;
                // A store's write marks: its memory, and its size, or zero.
                std::optional<Memory> Stored = std::nullopt;
                std::int32_t StoredSize = 0;
                std::vector<std::uint32_t> Uses = {};
                std::vector<x86::Gp> Released = {};
            };

            static Step instruction(InstId id, std::initializer_list<Operand> operands)
            {
                Step step;
                step.Id = id;
                for (const Operand& operand : operands)
                {
                    step.Operands[step.Count++] = operand;
                }
                return step;
            }

            // Takes instruction: its uses done, what has to happen before it does, its checks,
            // and it.
            bool finish(Instruction instruction)
            {
                std::vector<x86::Gp> released = std::move(instruction.Released);
                for (const std::uint32_t use : instruction.Uses)
                {
                    consume(use, released);
                }
                if (instruction.Writes != Nothing && !beforeWrite(instruction.Writes))
                {
                    return false;
                }
                if (instruction.Flags == FlagEffect::Reads && m_FlagsChanged)
                {
                    return false;
                }
                if (instruction.Flags == FlagEffect::Writes)
                {
                    if (m_FlagsChanged)
                    {
                        return false;
                    }
                    m_FlagsChanged = true;
                }
                const Step& step = instruction.Selected;
                if (step.Id != x86::Inst::kIdNone)
                {
                    if (InstAPI::validate(Arch::kX64, BaseInst(step.Id), step.Operands.data(), step.Count) != asmjit::Error::kOk)
                    {
                        return false;
                    }
                }
                const bool marked = instruction.Stored && !instruction.Stored->Stack;
                if (marked)
                {
                    Step prepare;
                    prepare.What = Step::Kind::PreparePages;
                    prepare.Operands[0] = instruction.Stored->Guest;
                    prepare.Size = instruction.StoredSize;
                    m_Steps.push_back(prepare);
                }
                if (step.Id != x86::Inst::kIdNone)
                {
                    m_Steps.push_back(step);
                }
                if (marked)
                {
                    Step mark;
                    mark.What = Step::Kind::MarkPages;
                    mark.Size = instruction.StoredSize;
                    m_Steps.push_back(mark);
                }
                if (instruction.Writes != Nothing)
                {
                    m_Version[instruction.Writes] = instruction.Version;
                }
                if (instruction.Stored && instruction.Stored->Borrowed)
                {
                    released.push_back(*instruction.Stored->Borrowed);
                }
                for (const x86::Gp& reg : released)
                {
                    release(reg);
                }
                return true;
            }

            // Before guest register slot is written: what still reads what it holds moves to
            // a temporary.
            bool beforeWrite(std::uint32_t slot)
            {
                // What operations after this one read is the write's own value.
                for (std::uint32_t value = 0; value < m_At; value++)
                {
                    if (m_Remaining[value] == 0)
                    {
                        continue;
                    }
                    const Location& location = m_Location[value];
                    const bool inSlot = location.Where == Location::Kind::Pinned && location.Slot == slot && held(value);
                    const bool reads = location.Where == Location::Kind::None && isCurrent(value) && opOf(value).Immediate == slot;
                    if (!inSlot && !reads)
                    {
                        continue;
                    }
                    const std::optional<x86::Gp> temporary = allocate();
                    if (!temporary)
                    {
                        return false;
                    }
                    m_Steps.push_back(instruction(x86::Inst::kIdMov, { temporary->r32(), pinned(slot).r32() }));
                    m_Location[value] = { .Where = Location::Kind::Temporary, .Register = *temporary };
                }
                return true;
            }

            // Whether value is computed as part of root, where it is used.
            bool within(std::uint32_t value, std::uint32_t root) const
            {
                if (value == root)
                {
                    return true;
                }
                if (root == Nothing || held(root))
                {
                    return false;
                }
                const Operation& operation = opOf(root);
                for (std::uint32_t operand = 0; operand < bil::info(operation.Code).OperandCount; operand++)
                {
                    if (within(value, operation.Operands[operand]))
                    {
                        return true;
                    }
                }
                return false;
            }

            // Loads not yet done but for those of the statement whose operands are roots,
            // before it changes the guest's state: they are in order before it.
            bool loadsBefore(std::initializer_list<std::uint32_t> roots)
            {
                for (std::uint32_t value = 0; value < m_At; value++)
                {
                    bool own = false;
                    for (const std::uint32_t root : roots)
                    {
                        own = own || within(value, root);
                    }
                    if (opOf(value).Code == Opcode::Load && m_Remaining[value] != 0 && !held(value) && !own)
                    {
                        if (!materialize(value))
                        {
                            return false;
                        }
                    }
                }
                return true;
            }

            // The setstate of guest register that is value's only use, where value may be
            // computed into the register already: nothing between here and there reads the
            // register, leaves, or accesses memory.
            std::uint32_t destinationOf(std::uint32_t value) const
            {
                if (m_Remaining[value] != 1)
                {
                    return Nothing;
                }
                for (std::uint32_t i = m_At + 1; i < m_Ops.size(); i++)
                {
                    const Operation& operation = m_Ops[i];
                    if (operation.Code == Opcode::SetState && operation.Operands[0] == value && !m_Done[i])
                    {
                        const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                        if (!isRegisterSlot(slot) || slot == slots::ESP || operation.DataType != Type::I32)
                        {
                            return Nothing;
                        }
                        for (std::uint32_t between = m_At + 1; between < i; between++)
                        {
                            const Operation& other = m_Ops[between];
                            const bool reads = (other.Code == Opcode::GetState || other.Code == Opcode::SetState) && other.Immediate == slot;
                            const bool risky = other.Code == Opcode::Load || other.Code == Opcode::Store || other.Code == Opcode::FaultIf || other.Code == Opcode::ExitIf || other.Code == Opcode::AtomicRMW || other.Code == Opcode::CmpXchg;
                            if (reads || risky)
                            {
                                return Nothing;
                            }
                        }
                        return i;
                    }
                    if (bil::info(operation.Code).Terminator)
                    {
                        break;
                    }
                }
                return Nothing;
            }

            // Whether value's only use is the operand the block leaves with, which goes in R14.
            bool leavesWith(std::uint32_t value) const
            {
                const Operation& last = m_Ops.back();
                const bool takes = last.Code == Opcode::Indirect || last.Code == Opcode::CallIndirect || last.Code == Opcode::Return;
                return takes && last.Operands[0] == value && m_Remaining[value] == 1;
            }

            // value computed where it can be used from: the guest register its only use
            // writes, or a temporary it stays in.
            std::optional<x86::Gp> materialize(std::uint32_t value)
            {
                if (held(value))
                {
                    return heldRegister(value);
                }

                struct Deeper
                {
                    std::uint32_t& Depth;

                    explicit Deeper(std::uint32_t& depth) :
                        Depth(depth)
                    {
                        Depth++;
                    }

                    ~Deeper()
                    {
                        Depth--;
                    }
                } deeper(m_Depth);

                if (opOf(value).DataType == Type::I1 || bil::bitWidth(opOf(value).DataType) > 32)
                {
                    return std::nullopt;
                }
                const std::uint32_t setter = destinationOf(value);
                if (setter != Nothing)
                {
                    const auto slot = static_cast<std::uint32_t>(m_Ops[setter].Immediate);
                    if (!computeInto(value, { .Register = pinned(slot), .Slot = slot, .Version = m_WriteVersion[setter] }, false))
                    {
                        return std::nullopt;
                    }
                    m_Done[setter] = true;
                    return pinned(slot);
                }
                const std::optional<x86::Gp> temporary = allocate(leavesWith(value));
                if (!temporary)
                {
                    return std::nullopt;
                }
                if (!computeInto(value, { .Register = *temporary }, true))
                {
                    return std::nullopt;
                }
                m_Location[value] = { .Where = Location::Kind::Temporary, .Register = *temporary };
                return *temporary;
            }

            // The uses an instruction that computes value makes: the value itself where it is
            // used up there, its operands where it is kept.
            std::vector<std::uint32_t> usesOf(std::uint32_t value, bool kept) const
            {
                if (!kept)
                {
                    return { value };
                }
                const Operation& operation = opOf(value);
                std::vector<std::uint32_t> uses;
                for (std::uint32_t operand = 0; operand < bil::info(operation.Code).OperandCount; operand++)
                {
                    uses.push_back(operation.Operands[operand]);
                }
                return uses;
            }

            // A host instruction that writes target, which is the last of value's.
            bool last(const Target& target, std::uint32_t value, bool kept, Step step, FlagEffect flags = FlagEffect::None)
            {
                return finish({ .Selected = step, .Writes = target.Slot, .Version = target.Version, .Flags = flags, .Uses = usesOf(value, kept), .Released = lent() });
            }

            // One that writes target on the way.
            bool partway(const Target& target, Step step)
            {
                return finish({ .Selected = step, .Writes = target.Slot, .Version = target.Version, .Released = lent() });
            }

            static x86::Gp viewOf(const Target& target, std::uint32_t width)
            {
                return target.Register.is_gp8_hi() ? target.Register : sized(target.Register, width);
            }

            bool move(const Target& target, std::uint32_t width, const Operand& source)
            {
                if (sameRegister(source, target.Register))
                {
                    return true;
                }
                return partway(target, instruction(x86::Inst::kIdMov, { viewOf(target, width), source }));
            }

            // value computed into target. kept says whether value stays there, for more uses,
            // or is used up by the use it is computed for.
            bool computeInto(std::uint32_t value, const Target& target, bool kept)
            {
                if (m_Group.Kind != Form::None && value == m_Group.Root)
                {
                    return produce(target, kept);
                }
                const Operation& operation = opOf(value);
                const std::uint32_t width = bil::bitWidth(operation.DataType);
                if (width > 32 || operation.DataType == Type::I1)
                {
                    return false;
                }
                const x86::Gp wide = target.Register.r32();
                if (const std::optional<x86::Gp> source = registerOf(value, width))
                {
                    if (source->is_gp8_hi())
                    {
                        return last(target, value, kept, instruction(x86::Inst::kIdMovzx, { wide, *source }));
                    }
                    if (source->id() == target.Register.id())
                    {
                        return finish({ .Writes = Nothing, .Uses = usesOf(value, kept) });
                    }
                    return last(target, value, kept, instruction(x86::Inst::kIdMov, { wide, source->r32() }));
                }
                switch (operation.Code)
                {
                case Opcode::Const:
                    return last(target, value, kept, instruction(x86::Inst::kIdMov, { wide, Imm(static_cast<std::int32_t>(operation.Immediate)) }));
                case Opcode::GetState: {
                    // The guest's FS base, the thread's KPCR, from its home in the context.
                    if (operation.Immediate != slots::KPCR)
                    {
                        return false;
                    }
                    const std::uint32_t offset = lift::guestLayout().slot(slots::KPCR).Home.Offset;
                    return last(target, value, kept, instruction(x86::Inst::kIdMov, { wide, x86::dword_ptr(x86::r15, static_cast<std::int32_t>(offset)) }));
                }
                case Opcode::SignMask: {
                    // MOVMSKPS.
                    if (static_cast<LaneFormat>(operation.Auxiliary) != LaneFormat::F32x4 || !isCurrentVector(operation.Operands[0]))
                    {
                        return false;
                    }
                    return last(target, value, kept, instruction(x86::Inst::kIdMovmskps, { wide, vectorRegister(static_cast<std::uint32_t>(opOf(operation.Operands[0]).Immediate)) }));
                }
                case Opcode::Truncate: {
                    // MOVD from an MM register.
                    if (!isLowMM(value))
                    {
                        return false;
                    }
                    m_SelectedMMX = true;
                    return last(target, value, kept, instruction(x86::Inst::kIdMovd, { wide, mmRegister(static_cast<std::uint32_t>(opOf(operation.Operands[0]).Immediate)) }));
                }
                case Opcode::ShiftRightArithmetic: {
                    // EAX's sign into EDX: CDQ, which keeps the flags.
                    const std::optional<x86::Gp> source = registerOf(operation.Operands[0], 32);
                    if (width != 32 || !isConstant(operation.Operands[1], 31) || target.Register.id() != x86::edx.id() || !source || source->id() != x86::eax.id())
                    {
                        return false;
                    }
                    return last(target, value, kept, instruction(x86::Inst::kIdCdq, { x86::edx, x86::eax }));
                }
                case Opcode::Load: {
                    const std::optional<Memory> place = memoryOf(operation.Operands[0], width / 8);
                    if (!place)
                    {
                        return false;
                    }
                    const InstId id = width < 32 ? x86::Inst::kIdMovzx : x86::Inst::kIdMov;
                    Instruction selected{ .Selected = instruction(id, { wide, place->Access }), .Writes = target.Slot, .Version = target.Version, .Uses = usesOf(value, kept) };
                    if (place->Borrowed)
                    {
                        selected.Released.push_back(*place->Borrowed);
                    }
                    return finish(std::move(selected));
                }
                case Opcode::ZeroExtend:
                case Opcode::SignExtend: {
                    const std::uint32_t from = bil::bitWidth(opOf(operation.Operands[0]).DataType);
                    if (from == 1 && operation.Code == Opcode::ZeroExtend)
                    {
                        const std::optional<x86::CondCode> condition = conditionOf(operation.Operands[0]);
                        if (!condition)
                        {
                            return false;
                        }
                        if (!finish({ .Selected = instruction(x86::Inst::setcc_from_cond(*condition), { target.Register.r8() }), .Writes = target.Slot, .Version = target.Version, .Flags = FlagEffect::Reads }))
                        {
                            return false;
                        }
                        return last(target, value, kept, instruction(x86::Inst::kIdMovzx, { wide, target.Register.r8() }));
                    }
                    if (from != 8 && from != 16)
                    {
                        return false;
                    }
                    const std::optional<Operand> source = operandOf(operation.Operands[0], from, false, true);
                    if (!source)
                    {
                        return false;
                    }
                    return last(target, value, kept, instruction(operation.Code == Opcode::ZeroExtend ? x86::Inst::kIdMovzx : x86::Inst::kIdMovsx, { wide, *source }));
                }
                case Opcode::Add:
                case Opcode::Sub:
                case Opcode::ShiftLeft: {
                    AddressForm form;
                    if (!address(value, form))
                    {
                        return false;
                    }
                    return last(target, value, kept, instruction(x86::Inst::kIdLea, { wide, form.wide() }));
                }
                case Opcode::Not:
                case Opcode::ByteSwap: {
                    if (operation.Code == Opcode::ByteSwap && width != 32)
                    {
                        return false;
                    }
                    const std::uint32_t source = operation.Operands[0];
                    const std::optional<x86::Gp> in = registerOf(source, width);
                    if (!in || in->id() != target.Register.id() || in->is_gp8_hi())
                    {
                        const std::optional<Operand> operand = operandOf(source, width, true, true);
                        if (!operand || !move(target, width, *operand))
                        {
                            return false;
                        }
                    }
                    const InstId id = operation.Code == Opcode::Not ? x86::Inst::kIdNot : x86::Inst::kIdBswap;
                    return last(target, value, kept, instruction(id, { sized(target.Register, width) }));
                }
                case Opcode::FloatToInt: {
                    // CVTTSS2SI, or CVTSS2SI where the single is rounded as MXCSR says.
                    std::uint32_t source = operation.Operands[0];
                    InstId id = x86::Inst::kIdCvttss2si;
                    const Operation& rounded = opOf(source);
                    if (rounded.Code == Opcode::FRound)
                    {
                        if (!isVectorRounding(rounded.Operands[1]))
                        {
                            return false;
                        }
                        id = x86::Inst::kIdCvtss2si;
                        source = rounded.Operands[0];
                    }
                    if (width != 32 || opOf(source).DataType != Type::F32)
                    {
                        return false;
                    }
                    const std::optional<Operand> single = vectorOperandOf(source, 4);
                    if (!single)
                    {
                        return false;
                    }
                    return last(target, value, kept, instruction(id, { wide, *single }));
                }
                case Opcode::Select: {
                    // CMOV, at 32 bits, whose low bits are the value.
                    const std::optional<x86::CondCode> condition = conditionOf(operation.Operands[0]);
                    const std::optional<x86::Gp> chosen = registerOf(operation.Operands[1], 32);
                    const std::optional<x86::Gp> otherwise = registerOf(operation.Operands[2], 32);
                    const Operation& loaded = opOf(operation.Operands[1]);
                    const bool fromMemory = !chosen && loaded.Code == Opcode::Load && loaded.DataType == Type::I32;
                    if (!condition || !otherwise || (!chosen && !fromMemory) || (chosen && chosen->id() == target.Register.id()))
                    {
                        return false;
                    }
                    if (!move(target, 32, *otherwise))
                    {
                        return false;
                    }
                    // From memory, which CMOV reads whatever the condition, as the lifter
                    // does: its address formed after the move, from what is current then.
                    std::optional<Operand> source = chosen;
                    if (fromMemory)
                    {
                        source = operandOf(operation.Operands[1], 32, false, true);
                        if (!source || !source->is_mem())
                        {
                            return false;
                        }
                    }
                    return last(target, value, kept, instruction(x86::Inst::cmovcc_from_cond(*condition), { wide, *source }), FlagEffect::Reads);
                }
                default:
                    return false;
                }
            }

            // Whether value is in register reg already, as a guest register or its view.
            bool isIn(std::uint32_t value, const x86::Gp& reg, std::uint32_t width) const
            {
                const std::optional<x86::Gp> in = registerOf(value, width);
                return in && in->id() == reg.id() && in->is_gp8_hi() == reg.is_gp8_hi();
            }

            // The status flags' group root computed into target, by the host instruction that
            // sets them.
            bool produce(const Target& target, bool kept)
            {
                const Group& group = m_Group;
                const FormInfo& info = infoOf(group.Kind);
                const std::uint32_t root = group.Root;
                const std::uint32_t width = bil::bitWidth(opOf(root).DataType);
                const x86::Gp reg = viewOf(target, width);
                std::uint32_t left = group.Left;
                std::uint32_t right = group.Right;
                m_Produced = true;
                if (group.Kind == Form::Multiply)
                {
                    if (opOf(left).Code == Opcode::Const)
                    {
                        std::swap(left, right);
                    }
                    if (opOf(right).Code == Opcode::Const)
                    {
                        const std::optional<Operand> source = operandOf(left, width, false, true);
                        if (!source)
                        {
                            return false;
                        }
                        return last(target, root, kept, instruction(x86::Inst::kIdImul, { reg, *source, immediateOf(opOf(right).Immediate, width) }), FlagEffect::Writes);
                    }
                }
                if (info.Arity == 2 && !isIn(left, reg, width) && info.Commutative && isIn(right, reg, width))
                {
                    std::swap(left, right);
                }
                if (!isIn(left, reg, width))
                {
                    const std::optional<Operand> source = operandOf(left, width, true, true);
                    if (!source || !move(target, width, *source))
                    {
                        return false;
                    }
                }
                Step step;
                switch (info.Arity)
                {
                case 1:
                    step = instruction(info.Id, { reg });
                    break;
                case 2: {
                    const bool immediate = group.Kind != Form::Multiply;
                    const std::optional<Operand> source = operandOf(right, width, immediate, true);
                    if (!source)
                    {
                        return false;
                    }
                    step = instruction(info.Id, { reg, *source });
                    break;
                }
                default:
                    step = instruction(info.Id, { reg, countOperand(group) });
                    break;
                }
                return last(target, root, kept, step, FlagEffect::Writes);
            }

            // A shift's or rotate's count: CL, or the constant.
            static Operand countOperand(const Group& group)
            {
                if (group.Counted != Nothing)
                {
                    return x86::cl;
                }
                return Imm(group.Count);
            }

            // The group's root computed into memory, where the store whose value it is
            // writes it to where its left operand was loaded from.
            bool produceInMemory(std::uint32_t store, const Memory& place)
            {
                const Group& group = m_Group;
                const FormInfo& info = infoOf(group.Kind);
                const std::uint32_t width = bil::bitWidth(opOf(group.Root).DataType);
                if (group.Kind == Form::Multiply)
                {
                    return false;
                }
                Step step;
                switch (info.Arity)
                {
                case 1:
                    step = instruction(info.Id, { place.Access });
                    break;
                case 2: {
                    const std::optional<Operand> source = operandOf(group.Right, width, true, false);
                    if (!source)
                    {
                        return false;
                    }
                    step = instruction(info.Id, { place.Access, *source });
                    break;
                }
                default:
                    step = instruction(info.Id, { place.Access, countOperand(group) });
                    break;
                }
                m_Produced = true;
                const Operation& operation = m_Ops[store];
                return finish({ .Selected = step, .Flags = FlagEffect::Writes, .Stored = place, .StoredSize = static_cast<std::int32_t>(width / 8), .Uses = { operation.Operands[0], operation.Operands[1] } });
            }

            // Whether value is the load from address that only one operation uses.
            bool isLoadFrom(std::uint32_t value, std::uint32_t address) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::Load && operation.Operands[0] == address && m_Remaining[value] == 1 && !held(value);
            }

            // The group's flags, where nothing used the root: CMP or TEST, or the root in a
            // temporary.
            bool produceFlags()
            {
                const Group& group = m_Group;
                const std::uint32_t width = bil::bitWidth(opOf(group.Root).DataType);
                if (group.Kind == Form::CompareSingle)
                {
                    const std::optional<Operand> first = vectorOperandOf(group.Left, 4);
                    const std::optional<Operand> second = first ? vectorOperandOf(group.Right, 4) : std::nullopt;
                    if (!first || !first->is_reg() || !second)
                    {
                        return false;
                    }
                    m_Produced = true;
                    return finish({ .Selected = instruction(infoOf(group.Kind).Id, { *first, *second }), .Flags = FlagEffect::Writes, .Uses = usesOf(group.Root, true), .Released = lent() });
                }
                if (group.Kind == Form::Sub || group.Kind == Form::And)
                {
                    std::uint32_t left = group.Left;
                    std::uint32_t right = group.Right;
                    if (group.Kind == Form::And && opOf(left).Code == Opcode::Const)
                    {
                        std::swap(left, right);
                    }
                    const std::optional<Operand> first = operandOf(left, width, false, true);
                    if (!first)
                    {
                        return false;
                    }
                    const std::optional<Operand> second = operandOf(right, width, true, !first->is_mem());
                    if (!second)
                    {
                        return false;
                    }
                    m_Produced = true;
                    const InstId id = group.Kind == Form::Sub ? x86::Inst::kIdCmp : x86::Inst::kIdTest;
                    return finish({ .Selected = instruction(id, { *first, *second }), .Flags = FlagEffect::Writes, .Uses = usesOf(group.Root, true), .Released = lent() });
                }
                const std::optional<x86::Gp> temporary = allocate();
                if (!temporary)
                {
                    return false;
                }
                if (!produce({ .Register = *temporary }, true))
                {
                    return false;
                }
                release(*temporary);
                return true;
            }

            // Addresses.

            bool place(AddressForm& form, const x86::Gp& reg, std::uint32_t shift)
            {
                if (shift == 0 && !form.Base)
                {
                    form.Base = reg;
                    return true;
                }
                if (!form.Index)
                {
                    form.Index = reg;
                    form.Shift = shift;
                    return true;
                }
                if (shift == 0 && form.Shift == 0 && !form.Base)
                {
                    form.Base = reg;
                    return true;
                }
                return false;
            }

            // value as base, index and displacement, without computing anything but what
            // is not an address's arithmetic.
            bool address(std::uint32_t value, AddressForm& form)
            {
                const Operation& operation = opOf(value);
                if (operation.DataType != Type::I32)
                {
                    return false;
                }
                if (operation.Code == Opcode::Const)
                {
                    form.Displacement += static_cast<std::uint32_t>(operation.Immediate);
                    return true;
                }
                if (const std::optional<x86::Gp> reg = registerOf(value, 32))
                {
                    form.Stack = form.Stack || reg->id() == x86::r9.id();
                    return place(form, *reg, 0);
                }
                if (held(value))
                {
                    return false;
                }
                switch (operation.Code)
                {
                case Opcode::Add:
                    return address(operation.Operands[0], form) && address(operation.Operands[1], form);
                case Opcode::Sub:
                    if (opOf(operation.Operands[1]).Code != Opcode::Const)
                    {
                        return false;
                    }
                    form.Displacement -= static_cast<std::uint32_t>(opOf(operation.Operands[1]).Immediate);
                    return address(operation.Operands[0], form);
                case Opcode::ShiftLeft: {
                    const Operation& count = opOf(operation.Operands[1]);
                    const std::optional<x86::Gp> reg = registerOf(operation.Operands[0], 32);
                    if (count.Code != Opcode::Const || count.Immediate > 3 || !reg || form.Index)
                    {
                        return false;
                    }
                    form.Index = *reg;
                    form.Shift = static_cast<std::uint32_t>(count.Immediate);
                    return true;
                }
                default: {
                    const std::optional<x86::Gp> reg = materialize(value);
                    return reg && place(form, reg->r32(), 0);
                }
                }
            }

            // The guest memory at address, of size bytes.
            std::optional<Memory> memoryOf(std::uint32_t address, std::uint32_t size)
            {
                AddressForm form;
                if (!this->address(address, form))
                {
                    return std::nullopt;
                }
                Memory memory;
                memory.Stack = form.Stack;
                memory.Guest = form.wide();
                const auto displacement = static_cast<std::int32_t>(form.Displacement);
                const bool registers = form.Base || form.Index;
                // The stack's addresses never wrap around 4 GB: R9 is the guest's ESP, plus
                // the base where there is one.
                if (form.Stack && !form.Index)
                {
                    memory.Access = x86::ptr(x86::r9, displacement, size);
                    return memory;
                }
                if (!m_Based)
                {
                    if (form.Base && form.Index)
                    {
                        memory.Access = x86::ptr(form.Base->r32(), form.Index->r32(), form.Shift, displacement, size);
                    }
                    else if (form.Base)
                    {
                        memory.Access = x86::ptr(form.Base->r32(), displacement, size);
                    }
                    else if (form.Index)
                    {
                        memory.Access = x86::ptr_abs(form.Displacement, form.Index->r32(), form.Shift, size);
                    }
                    else if (!registers && displacement >= 0)
                    {
                        memory.Access = x86::ptr_abs(form.Displacement, size);
                    }
                    else
                    {
                        return borrowed(form, size);
                    }
                    return memory;
                }
                const bool shortDisplacement = displacement > -0x10000 && displacement < 0x10000;
                if (form.Base && !form.Index && shortDisplacement)
                {
                    memory.Access = x86::ptr(x86::r12, form.Base->r64(), 0, displacement, size);
                }
                else if (!registers && displacement >= 0)
                {
                    memory.Access = x86::ptr(x86::r12, displacement, size);
                }
                else
                {
                    return borrowed(form, size);
                }
                return memory;
            }

            // The address computed into a temporary, which the access borrows.
            std::optional<Memory> borrowed(const AddressForm& form, std::uint32_t size)
            {
                const std::optional<x86::Gp> temporary = allocate();
                if (!temporary)
                {
                    return std::nullopt;
                }
                m_Steps.push_back(instruction(x86::Inst::kIdLea, { temporary->r32(), form.wide() }));
                Memory memory;
                memory.Stack = form.Stack && !form.Index;
                memory.Guest = x86::ptr(temporary->r64());
                memory.Borrowed = *temporary;
                memory.Access = m_Based ? x86::ptr(x86::r12, temporary->r64(), 0, 0, size) : x86::ptr(temporary->r32(), 0, size);
                return memory;
            }

            // Conditions.

            std::optional<x86::CondCode> conditionOf(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const auto flag = [&](std::uint32_t operand) -> std::uint32_t
                {
                    const Operation& read = opOf(operand);
                    return read.Code == Opcode::GetState && isStatusSlot(static_cast<std::uint32_t>(read.Immediate)) ? static_cast<std::uint32_t>(read.Immediate) : Nothing;
                };
                switch (operation.Code)
                {
                case Opcode::GetState:
                    switch (flag(value))
                    {
                    case slots::CF:
                        return x86::CondCode::kC;
                    case slots::PF:
                        return x86::CondCode::kP;
                    case slots::ZF:
                        return x86::CondCode::kZ;
                    case slots::SF:
                        return x86::CondCode::kS;
                    case slots::OF:
                        return x86::CondCode::kO;
                    default:
                        return std::nullopt;
                    }
                case Opcode::Not: {
                    const std::optional<x86::CondCode> inner = conditionOf(operation.Operands[0]);
                    if (!inner)
                    {
                        return std::nullopt;
                    }
                    return x86::negate_cond(*inner);
                }
                case Opcode::Xor: {
                    const std::uint32_t a = flag(operation.Operands[0]);
                    const std::uint32_t b = flag(operation.Operands[1]);
                    if ((a == slots::SF && b == slots::OF) || (a == slots::OF && b == slots::SF))
                    {
                        return x86::CondCode::kL;
                    }
                    return std::nullopt;
                }
                case Opcode::Or: {
                    const std::uint32_t a = flag(operation.Operands[0]);
                    const std::uint32_t b = flag(operation.Operands[1]);
                    if ((a == slots::CF && b == slots::ZF) || (a == slots::ZF && b == slots::CF))
                    {
                        return x86::CondCode::kBE;
                    }
                    const std::optional<x86::CondCode> other = conditionOf(operation.Operands[1]);
                    if (a == slots::ZF && other == x86::CondCode::kL)
                    {
                        return x86::CondCode::kLE;
                    }
                    return std::nullopt;
                }
                default:
                    return std::nullopt;
                }
            }

            // Vectors.

            // Whether value is a getstate of an XMM register that no setstate has changed
            // before the operation being selected.
            bool isCurrentVector(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                if (operation.Code != Opcode::GetState || !isVectorSlot(slot))
                {
                    return false;
                }
                for (std::uint32_t i = value + 1; i < m_At; i++)
                {
                    if (m_Ops[i].Code == Opcode::SetState && m_Ops[i].Immediate == slot)
                    {
                        return false;
                    }
                }
                return true;
            }

            // Whether value is a getstate of an MM register that no setstate has changed
            // before the operation being selected.
            bool isCurrentMM(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                if (operation.Code != Opcode::GetState || !isMMSlot(slot))
                {
                    return false;
                }
                for (std::uint32_t i = value + 1; i < m_At; i++)
                {
                    if (m_Ops[i].Code == Opcode::SetState && m_Ops[i].Immediate == slot)
                    {
                        return false;
                    }
                }
                return true;
            }

            bool isMMIn(std::uint32_t value, std::uint32_t slot) const
            {
                return isCurrentMM(value) && opOf(value).Immediate == slot;
            }

            // Whether value is the low doubleword of a current MM register.
            bool isLowMM(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::Truncate && operation.DataType == Type::I32 && isCurrentMM(operation.Operands[0]);
            }

            // The quadword value is the low quadword of, where it is a vector the lifter
            // made of one, zero above: Nothing where it is not.
            std::uint32_t quadwordIn(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::InsertLane || operation.Immediate != 0 || static_cast<LaneFormat>(operation.Auxiliary) != LaneFormat::I64x2 || !isConstant(operation.Operands[0], 0))
                {
                    return Nothing;
                }
                return operation.Operands[1];
            }

            // value as the source of an MMX instruction: a current MM register, or memory
            // it is loaded from.
            std::optional<Operand> quadwordOperandOf(std::uint32_t value)
            {
                if (value == Nothing)
                {
                    return std::nullopt;
                }
                if (isCurrentMM(value))
                {
                    return mmRegister(static_cast<std::uint32_t>(opOf(value).Immediate));
                }
                return vectorOperandOf(value, 8);
            }

            // An MM register: moved, loaded, or computed into by one MMX instruction, the
            // register the first operand of what computes it.
            bool setMMX(std::uint32_t slot, std::uint32_t value)
            {
                const x86::Mm target = mmRegister(slot);
                const Operation& operation = opOf(value);
                std::optional<Operand> source;
                InstId id = x86::Inst::kIdNone;
                const auto onTarget = [&](std::uint32_t vector)
                {
                    return isMMIn(quadwordIn(vector), slot);
                };
                if (isMMIn(value, slot))
                {
                    return finish({ .Uses = { value } });
                }
                if (isCurrentMM(value) || (operation.Code == Opcode::Load && operation.DataType == Type::I64))
                {
                    id = x86::Inst::kIdMovq;
                    source = quadwordOperandOf(value);
                }
                else if (operation.Code == Opcode::ZeroExtend && opOf(operation.Operands[0]).DataType == Type::I32)
                {
                    id = x86::Inst::kIdMovd;
                    source = operandOf(operation.Operands[0], 32, false, true);
                }
                else if (operation.Code == Opcode::ExtractLane && static_cast<LaneFormat>(operation.Auxiliary) == LaneFormat::I64x2)
                {
                    const Operation& vector = opOf(operation.Operands[0]);
                    const std::uint32_t lane = static_cast<std::uint32_t>(operation.Immediate);
                    if (lane == 0 && vector.Code == Opcode::VFloatToInt && static_cast<LaneFormat>(vector.Auxiliary) == LaneFormat::F32x4)
                    {
                        // CVTTPS2PI, or CVTPS2PI rounding as MXCSR says: two singles from an
                        // XMM register or memory.
                        if (isConstant(vector.Operands[1], 3))
                        {
                            id = x86::Inst::kIdCvttps2pi;
                        }
                        else if (isVectorRounding(vector.Operands[1]))
                        {
                            id = x86::Inst::kIdCvtps2pi;
                        }
                        const std::uint32_t loaded = quadwordIn(vector.Operands[0]);
                        source = loaded == Nothing ? vectorOperandOf(vector.Operands[0], 16) : vectorOperandOf(loaded, 8);
                    }
                    else if (lane == 1)
                    {
                        // PUNPCKH.
                        id = mmxFormOf(MMXHighTable, vector);
                        if (id != x86::Inst::kIdNone && onTarget(vector.Operands[0]))
                        {
                            source = quadwordOperandOf(quadwordIn(vector.Operands[1]));
                        }
                    }
                    else if (const InstId pack = mmxFormOf(MMXPackTable, vector); pack != x86::Inst::kIdNone)
                    {
                        // Packs: dest's quadword and source's joined.
                        const Operation& joined = opOf(vector.Operands[0]);
                        const bool joins = vector.Operands[1] == vector.Operands[0] && joined.Code == Opcode::InsertLane && joined.Immediate == 1 && static_cast<LaneFormat>(joined.Auxiliary) == LaneFormat::I64x2 && onTarget(joined.Operands[0]);
                        if (joins)
                        {
                            id = pack;
                            source = quadwordOperandOf(joined.Operands[1]);
                        }
                    }
                    else if (const InstId shift = mmxFormOf(MMXShiftTable, vector); shift != x86::Inst::kIdNone)
                    {
                        if (onTarget(vector.Operands[0]))
                        {
                            id = shift;
                            const Operation& count = opOf(vector.Operands[1]);
                            if (count.Code == Opcode::Const)
                            {
                                source = Imm(static_cast<std::uint8_t>(count.Immediate));
                            }
                            else
                            {
                                source = quadwordOperandOf(vector.Operands[1]);
                            }
                        }
                    }
                    else if (const InstId binary = mmxFormOf(MMXFormTable, vector); binary != x86::Inst::kIdNone)
                    {
                        if (onTarget(vector.Operands[0]))
                        {
                            id = binary;
                            source = quadwordOperandOf(quadwordIn(vector.Operands[1]));
                        }
                    }
                }
                if (id == x86::Inst::kIdNone || !source)
                {
                    return false;
                }
                if (!finish({ .Selected = instruction(id, { target, *source }), .Uses = { value }, .Released = lent() }))
                {
                    return false;
                }
                m_SelectedMMX = true;
                // Nothing still reads what the register held.
                for (std::uint32_t read = 0; read < m_At; read++)
                {
                    if (m_Remaining[read] != 0 && isMMIn(read, slot))
                    {
                        return false;
                    }
                }
                return true;
            }

            // MOVQ and MOVD: an MM register, or its low doubleword, stored.
            bool storeMMX(std::uint32_t index)
            {
                const Operation& operation = m_Ops[index];
                const std::uint32_t value = operation.Operands[1];
                const std::uint32_t bytes = bil::bitWidth(operation.DataType) / 8;
                const std::optional<Memory> place = memoryOf(operation.Operands[0], bytes);
                if (!place)
                {
                    return false;
                }
                const std::uint32_t read = bytes == 8 ? value : opOf(value).Operands[0];
                const InstId id = bytes == 8 ? x86::Inst::kIdMovq : x86::Inst::kIdMovd;
                m_SelectedMMX = true;
                return finish({ .Selected = instruction(id, { place->Access, mmRegister(static_cast<std::uint32_t>(opOf(read).Immediate)) }), .Stored = place, .StoredSize = static_cast<std::int32_t>(bytes), .Uses = { operation.Operands[0], value } });
            }

            // Whether value is the low single of a current XMM register.
            bool isLowLane(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::ExtractLane && operation.Immediate == 0 && static_cast<bil::LaneFormat>(operation.Auxiliary) == bil::LaneFormat::F32x4 && isCurrentVector(operation.Operands[0]);
            }

            // value as the source of an SSE instruction: of 4 bytes, the low single of an
            // XMM register; of 16, all of one; or memory it is loaded from.
            std::optional<Operand> vectorOperandOf(std::uint32_t value, std::uint32_t bytes)
            {
                const Operation& operation = opOf(value);
                if (bytes == 4 && isLowLane(value))
                {
                    return vectorRegister(static_cast<std::uint32_t>(opOf(operation.Operands[0]).Immediate));
                }
                if (bytes == 16 && isCurrentVector(value))
                {
                    return vectorRegister(static_cast<std::uint32_t>(operation.Immediate));
                }
                if (operation.Code == Opcode::Load && m_Remaining[value] == 1 && bil::bitWidth(operation.DataType) == bytes * 8)
                {
                    const std::optional<Memory> place = memoryOf(operation.Operands[0], bytes);
                    if (!place)
                    {
                        return std::nullopt;
                    }
                    if (place->Borrowed)
                    {
                        m_Lent.push_back({ m_Depth, *place->Borrowed });
                    }
                    return place->Access;
                }
                return std::nullopt;
            }

            // Whether value is slot as the instruction found it.
            bool isVectorIn(std::uint32_t value, std::uint32_t slot) const
            {
                return isCurrentVector(value) && opOf(value).Immediate == slot;
            }

            // VShuffle's lanes as SHUFPS's order: lanes 0 and 1 from the first operand, 2 and
            // 3 from the second.
            static std::optional<Imm> shuffleOrder(std::uint64_t lanes)
            {
                std::uint32_t order = 0;
                for (std::uint32_t i = 0; i < 4; i++)
                {
                    const auto from = static_cast<std::uint32_t>((lanes >> (i * 4)) & 0xF);
                    const std::uint32_t operand = i >= 2 ? 4 : 0;
                    if (from < operand || from >= operand + 4)
                    {
                        return std::nullopt;
                    }
                    order |= (from - operand) << (i * 2);
                }
                return Imm(static_cast<std::uint8_t>(order));
            }

            // MXCSR's rounding control, as Lifter::vectorRoundingMode reads it.
            bool isVectorRounding(std::uint32_t value) const
            {
                const Operation& mode = opOf(value);
                const Operation& control = opOf(mode.Operands[0]);
                return mode.Code == Opcode::Extract && mode.Immediate == 13 && mode.Auxiliary == 2 && control.Code == Opcode::GetState && control.Immediate == slots::MXCSR;
            }

            // Whether value is the low lane of a single-precision compare of slot, as it was,
            // with something.
            bool isLowMaskOf(std::uint32_t value, std::uint32_t slot) const
            {
                const Operation& lane = opOf(value);
                if (lane.Code != Opcode::ExtractLane || lane.Immediate != 0 || static_cast<LaneFormat>(lane.Auxiliary) != LaneFormat::I32x4)
                {
                    return false;
                }
                const Operation& compare = opOf(lane.Operands[0]);
                return compare.Code == Opcode::VFCmp && static_cast<LaneFormat>(compare.Auxiliary) == LaneFormat::F32x4 && isVectorIn(compare.Operands[0], slot);
            }

            // Whether value is a current XMM register's low or high quadword.
            bool isQuadwordOf(std::uint32_t value) const
            {
                const Operation& operation = opOf(value);
                return operation.Code == Opcode::ExtractLane && static_cast<LaneFormat>(operation.Auxiliary) == LaneFormat::I64x2 && operation.Immediate <= 1 && isCurrentVector(operation.Operands[0]);
            }

            // A scalar SSE instruction's source the lifter made a vector of: an XMM register,
            // or a single loaded into the low lane of zeros.
            std::optional<Operand> singleSourceOf(std::uint32_t value)
            {
                if (isCurrentVector(value))
                {
                    return vectorRegister(static_cast<std::uint32_t>(opOf(value).Immediate));
                }
                const Operation& operation = opOf(value);
                if (operation.Code != Opcode::InsertLane || operation.Immediate != 0 || static_cast<LaneFormat>(operation.Auxiliary) != LaneFormat::I32x4 || !isConstant(operation.Operands[0], 0))
                {
                    return std::nullopt;
                }
                return vectorOperandOf(operation.Operands[1], 4);
            }

            // A quadword of an XMM register replaced, the rest kept: MOVLPS and MOVHPS from
            // memory, MOVLHPS and MOVHLPS, and CVTPI2PS's two singles.
            bool quadwordInto(const Operation& operation, InstId& id, std::optional<Operand>& source)
            {
                const std::uint32_t half = static_cast<std::uint32_t>(operation.Immediate);
                const std::uint32_t part = operation.Operands[1];
                const Operation& partOperation = opOf(part);
                if (partOperation.Code == Opcode::Load && partOperation.DataType == Type::I64)
                {
                    id = half == 0 ? x86::Inst::kIdMovlps : x86::Inst::kIdMovhps;
                    source = vectorOperandOf(part, 8);
                    return true;
                }
                if (isQuadwordOf(part) && partOperation.Immediate != half)
                {
                    id = half == 1 ? x86::Inst::kIdMovlhps : x86::Inst::kIdMovhlps;
                    source = vectorRegister(static_cast<std::uint32_t>(opOf(partOperation.Operands[0]).Immediate));
                    return true;
                }
                const Operation& converted = opOf(partOperation.Operands[0]);
                if (half != 0 || partOperation.Code != Opcode::ExtractLane || partOperation.Immediate != 0 || converted.Code != Opcode::VIntToFloat || static_cast<LaneFormat>(converted.Auxiliary) != LaneFormat::I32x4)
                {
                    return false;
                }
                // From an MM register, which enters MMX, or memory.
                const std::uint32_t quadword = quadwordIn(converted.Operands[0]);
                id = x86::Inst::kIdCvtpi2ps;
                source = quadwordOperandOf(quadword);
                m_SelectedMMX = m_SelectedMMX || (source && source->is_reg());
                return true;
            }

            // An XMM register: moved, loaded, or computed into by one SSE instruction, the
            // register the first operand of what computes it.
            bool setVector(std::uint32_t slot, std::uint32_t value)
            {
                const x86::Vec target = vectorRegister(slot);
                const Operation& operation = opOf(value);
                std::optional<Operand> source;
                std::optional<Imm> order;
                InstId id = x86::Inst::kIdNone;
                const auto lanes = static_cast<LaneFormat>(operation.Auxiliary);
                if (isVectorIn(value, slot))
                {
                    return finish({ .Uses = { value } });
                }
                if (operation.Code == Opcode::VShuffle && lanes == LaneFormat::F32x4 && isVectorIn(operation.Operands[0], slot))
                {
                    // SHUFPS: lanes 0 and 1 from the register, 2 and 3 from the source.
                    order = shuffleOrder(operation.Immediate);
                    id = order ? x86::Inst::kIdShufps : x86::Inst::kIdNone;
                    source = vectorOperandOf(operation.Operands[1], 16);
                }
                else if (operation.Code == Opcode::VFCmp && lanes == LaneFormat::F32x4 && isVectorIn(operation.Operands[0], slot))
                {
                    id = x86::Inst::kIdCmpps;
                    order = Imm(static_cast<std::uint8_t>(operation.Immediate));
                    source = vectorOperandOf(operation.Operands[1], 16);
                }
                else if (operation.Code == Opcode::InsertLane && lanes == LaneFormat::I32x4 && isVectorIn(operation.Operands[0], slot) && isLowMaskOf(operation.Operands[1], slot))
                {
                    // CMPSS: the low lane's mask.
                    const Operation& compare = opOf(opOf(operation.Operands[1]).Operands[0]);
                    id = x86::Inst::kIdCmpss;
                    order = Imm(static_cast<std::uint8_t>(compare.Immediate));
                    source = singleSourceOf(compare.Operands[1]);
                }
                else if (operation.Code == Opcode::InsertLane && lanes == LaneFormat::I64x2 && isVectorIn(operation.Operands[0], slot))
                {
                    if (!quadwordInto(operation, id, source))
                    {
                        return false;
                    }
                }
                else if (isCurrentVector(value) || (operation.Code == Opcode::Load && operation.DataType == Type::V128))
                {
                    // MOVUPS: bIL's loads have no alignment of their own.
                    id = isCurrentVector(value) ? x86::Inst::kIdMovaps : x86::Inst::kIdMovups;
                    source = vectorOperandOf(value, 16);
                }
                else if (operation.Code == Opcode::InsertLane && operation.Immediate == 0)
                {
                    const std::uint32_t part = operation.Operands[1];
                    const Operation& partOperation = opOf(part);
                    const auto lanes = static_cast<bil::LaneFormat>(operation.Auxiliary);
                    if (lanes == bil::LaneFormat::I32x4 && isConstant(operation.Operands[0], 0) && partOperation.Code == Opcode::Load && partOperation.DataType == Type::I32)
                    {
                        // MOVSS's load, which zeroes the other lanes.
                        id = x86::Inst::kIdMovss;
                        source = vectorOperandOf(part, 4);
                    }
                    else if (!isVectorIn(operation.Operands[0], slot) || lanes != bil::LaneFormat::F32x4)
                    {
                        return false;
                    }
                    else if (isLowLane(part))
                    {
                        if (isVectorIn(partOperation.Operands[0], slot))
                        {
                            return finish({ .Uses = { value } });
                        }
                        id = x86::Inst::kIdMovss;
                        source = vectorOperandOf(part, 4);
                    }
                    else if (partOperation.Code == Opcode::IntToFloat && opOf(partOperation.Operands[0]).DataType == Type::I32)
                    {
                        id = x86::Inst::kIdCvtsi2ss;
                        source = operandOf(partOperation.Operands[0], 32, false, true);
                    }
                    else if (const InstId scalar = formOf(ScalarFormTable, partOperation.Code); scalar != x86::Inst::kIdNone && partOperation.DataType == Type::F32)
                    {
                        // By shape: a rounded operation's last operand is its environment.
                        const bil::Shape shape = bil::info(partOperation.Code).Shape;
                        const bool binary = shape == bil::Shape::FloatBinary || shape == bil::Shape::RoundedBinary;
                        if (binary && !(isLowLane(partOperation.Operands[0]) && isVectorIn(opOf(partOperation.Operands[0]).Operands[0], slot)))
                        {
                            return false;
                        }
                        id = scalar;
                        source = vectorOperandOf(partOperation.Operands[binary ? 1 : 0], 4);
                    }
                }
                else if (const InstId packed = formOf(PackedFormTable, operation.Code); packed != x86::Inst::kIdNone)
                {
                    const bool binary = bil::info(operation.Code).OperandCount == 2;
                    if (!isBitwise(operation.Code) && static_cast<bil::LaneFormat>(operation.Auxiliary) != bil::LaneFormat::F32x4)
                    {
                        return false;
                    }
                    if (binary && !isVectorIn(operation.Operands[0], slot))
                    {
                        return false;
                    }
                    id = packed;
                    source = vectorOperandOf(operation.Operands[binary ? 1 : 0], 16);
                }
                if (id == x86::Inst::kIdNone || !source)
                {
                    return false;
                }
                Step step = instruction(id, { target, *source });
                if (order)
                {
                    step = instruction(id, { target, *source, *order });
                }
                if (!finish({ .Selected = step, .Uses = { value }, .Released = lent() }))
                {
                    return false;
                }
                // Nothing still reads what the register held.
                for (std::uint32_t read = 0; read < m_At; read++)
                {
                    if (m_Remaining[read] != 0 && isVectorIn(read, slot))
                    {
                        return false;
                    }
                }
                return true;
            }

            // Statements.

            bool statement(const Operation& operation)
            {
                switch (operation.Code)
                {
                case Opcode::SetState:
                    return loadsBefore({ operation.Operands[0] }) && setState(operation);
                case Opcode::Store:
                    return loadsBefore({ operation.Operands[0], operation.Operands[1] }) && store(m_At);
                case Opcode::Fence:
                    return loadsBefore({}) && finish({ .Selected = instruction(x86::Inst::kIdMfence, {}) });
                case Opcode::Barrier:
                    return true;
                default:
                    // The rest computes values, done where they are used, or is lowered operation by
                    // operation.
                    return !effectful(operation);
                }
            }

            bool setState(const Operation& operation)
            {
                const auto slot = static_cast<std::uint32_t>(operation.Immediate);
                const std::uint32_t value = operation.Operands[0];
                if (isRegisterSlot(slot))
                {
                    return setRegister(slot, value);
                }
                if (isVectorSlot(slot))
                {
                    return setVector(slot, value);
                }
                if (isMMSlot(slot))
                {
                    return setMMX(slot, value);
                }
                // An MMX instruction's TOP of zero and tags all valid, which the host's
                // instruction leaves as it does: so long as one is selected.
                if ((slot == slots::FPUTop && isConstant(value, 0)) || (slot == slots::FPUTags && isConstant(value, 0xFF)))
                {
                    m_EntersMMX++;
                    return finish({ .Uses = { value } });
                }
                if (slot == slots::CF || slot == slots::DF)
                {
                    return setFlag(slot, value);
                }
                return false;
            }

            // CLC, STC and CMC; CLD and STD.
            bool setFlag(std::uint32_t slot, std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                InstId id = x86::Inst::kIdNone;
                FlagEffect effect = FlagEffect::Writes;
                if (operation.Code == Opcode::Const && slot == slots::CF)
                {
                    id = operation.Immediate != 0 ? x86::Inst::kIdStc : x86::Inst::kIdClc;
                }
                else if (operation.Code == Opcode::Const)
                {
                    id = operation.Immediate != 0 ? x86::Inst::kIdStd : x86::Inst::kIdCld;
                    effect = FlagEffect::None;
                }
                else if (slot == slots::CF && operation.Code == Opcode::Not && conditionOf(operation.Operands[0]) == x86::CondCode::kC)
                {
                    id = x86::Inst::kIdCmc;
                }
                else
                {
                    return false;
                }
                return finish({ .Selected = instruction(id, {}), .Flags = effect, .Uses = { value } });
            }

            bool setRegister(std::uint32_t slot, std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                if (operation.Code == Opcode::Insert)
                {
                    return setPart(slot, value);
                }
                if (operation.DataType != Type::I32)
                {
                    return false;
                }
                if (slot == slots::ESP && m_Based)
                {
                    return setBasedStack(value);
                }
                const Target target{ .Register = pinned(slot), .Slot = slot, .Version = m_WriteVersion[m_At] };
                if (isCurrent(value) && opOf(value).Immediate == slot)
                {
                    return finish({ .Uses = { value } });
                }
                return computeInto(value, target, false);
            }

            // ESP plus the base, in R9: LEA from R9 where ESP moves by a constant, from the
            // base and a temporary otherwise.
            bool setBasedStack(std::uint32_t value)
            {
                const Target target{ .Register = x86::r9, .Slot = slots::ESP, .Version = m_WriteVersion[m_At] };
                const bool isRoot = m_Group.Kind != Form::None && value == m_Group.Root;
                AddressForm form;
                if (!isRoot)
                {
                    const std::size_t steps = m_Steps.size();
                    if (address(value, form) && form.Stack && !form.Index && m_Steps.size() == steps)
                    {
                        return last(target, value, false, instruction(x86::Inst::kIdLea, { x86::r9, x86::ptr(x86::r9, static_cast<std::int32_t>(form.Displacement)) }));
                    }
                    if (m_Steps.size() != steps)
                    {
                        return false;
                    }
                }
                const std::optional<x86::Gp> temporary = allocate();
                if (!temporary || !computeInto(value, { .Register = *temporary }, false))
                {
                    return false;
                }
                return finish({ .Selected = instruction(x86::Inst::kIdLea, { x86::r9, x86::ptr(x86::r12, temporary->r64()) }), .Writes = slots::ESP, .Version = m_WriteVersion[m_At], .Released = { *temporary } });
            }

            // The flags as LAHF loads them: SF, ZF, AF, PF and CF in EFLAGS' places, bit 1 set,
            // as Lifter::loadFlags ors them together.
            bool isFlagByte(std::uint32_t value) const
            {
                constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 5> Place = { { { slots::CF, 0 }, { slots::PF, 2 }, { slots::AF, 4 }, { slots::ZF, 6 }, { slots::SF, 7 } } };
                std::uint32_t found = 0;
                std::uint32_t at = value;
                for (std::size_t i = Place.size(); i-- > 0;)
                {
                    const Operation& both = opOf(at);
                    if (both.Code != Opcode::Or || both.DataType != Type::I8)
                    {
                        return false;
                    }
                    const Operation& shifted = opOf(both.Operands[1]);
                    if (shifted.Code != Opcode::ShiftLeft || !isConstant(shifted.Operands[1], Place[i].second))
                    {
                        return false;
                    }
                    const Operation& extended = opOf(shifted.Operands[0]);
                    if (extended.Code != Opcode::ZeroExtend || opOf(extended.Operands[0]).Code != Opcode::GetState || opOf(extended.Operands[0]).Immediate != Place[i].first)
                    {
                        return false;
                    }
                    found++;
                    at = both.Operands[0];
                }
                return found == Place.size() && isConstant(at, 2);
            }

            // A write of part of a guest register: an insert into what the register held.
            bool setPart(std::uint32_t slot, std::uint32_t value)
            {
                const Operation& operation = opOf(value);
                const auto shift = static_cast<std::uint32_t>(operation.Immediate);
                const std::uint32_t width = operation.Auxiliary;
                if (!isCurrent(operation.Operands[0]) || opOf(operation.Operands[0]).Immediate != slot || operation.DataType != Type::I32)
                {
                    return false;
                }
                if (slot == slots::ESP && m_Based)
                {
                    return false;
                }
                x86::Gp view;
                if (shift == 0 && (width == 8 || width == 16))
                {
                    view = sized(pinned(slot), width);
                }
                else if (shift == 8 && width == 8 && slot < 4)
                {
                    view = x86::gpb_hi(slot);
                }
                else
                {
                    return false;
                }
                const Target target{ .Register = view, .Slot = slot, .Version = m_WriteVersion[m_At] };
                const std::uint32_t part = operation.Operands[1];
                const Operation& partOperation = opOf(part);
                if (m_Group.Kind != Form::None && part == m_Group.Root)
                {
                    return produce(target, false) && finish({ .Uses = { value } });
                }
                if (partOperation.Code == Opcode::ZeroExtend && opOf(partOperation.Operands[0]).DataType == Type::I1 && width == 8)
                {
                    const std::optional<x86::CondCode> condition = conditionOf(partOperation.Operands[0]);
                    if (!condition)
                    {
                        return false;
                    }
                    return finish({ .Selected = instruction(x86::Inst::setcc_from_cond(*condition), { view }), .Writes = slot, .Version = m_WriteVersion[m_At], .Flags = FlagEffect::Reads, .Uses = { value } });
                }
                if (view.id() == x86::ah.id() && view.is_gp8_hi() && isFlagByte(part))
                {
                    return finish({ .Selected = instruction(x86::Inst::kIdLahf, { x86::ah }), .Writes = slot, .Version = m_WriteVersion[m_At], .Flags = FlagEffect::Reads, .Uses = { value } });
                }
                if (isIn(part, view, width))
                {
                    return finish({ .Uses = { value } });
                }
                const std::optional<Operand> source = operandOf(part, width, true, true);
                if (!source)
                {
                    return false;
                }
                return finish({ .Selected = instruction(x86::Inst::kIdMov, { view, *source }), .Writes = slot, .Version = m_WriteVersion[m_At], .Uses = { value }, .Released = lent() });
            }

            bool store(std::uint32_t index)
            {
                const Operation& operation = m_Ops[index];
                const std::uint32_t address = operation.Operands[0];
                const std::uint32_t value = operation.Operands[1];
                const std::uint32_t width = bil::bitWidth(operation.DataType);
                if (isLowLane(value) || (operation.DataType == Type::V128 && isCurrentVector(value)))
                {
                    return storeVector(index);
                }
                if ((operation.DataType == Type::I64 && isCurrentMM(value)) || (operation.DataType == Type::I32 && isLowMM(value)))
                {
                    return storeMMX(index);
                }
                if (operation.DataType == Type::I64 && isQuadwordOf(value))
                {
                    // MOVLPS and MOVHPS: an XMM register's low or high quadword stored.
                    const std::optional<Memory> place = memoryOf(address, 8);
                    if (!place)
                    {
                        return false;
                    }
                    const Operation& half = opOf(value);
                    const InstId id = half.Immediate == 0 ? x86::Inst::kIdMovlps : x86::Inst::kIdMovhps;
                    return finish({ .Selected = instruction(id, { place->Access, vectorRegister(static_cast<std::uint32_t>(opOf(half.Operands[0]).Immediate)) }), .Stored = place, .StoredSize = 8, .Uses = { address, value } });
                }
                if (width > 32)
                {
                    return false;
                }
                const std::optional<Memory> place = memoryOf(address, width / 8);
                if (!place)
                {
                    return false;
                }
                const Operation& valueOperation = opOf(value);
                // Read-modify-write: the group's root, or NOT, of what is loaded from there.
                const bool isRoot = m_Group.Kind != Form::None && value == m_Group.Root;
                if (isRoot && isLoadFrom(m_Group.Left, address))
                {
                    return produceInMemory(index, *place);
                }
                if (!isRoot && valueOperation.Code == Opcode::Not && isLoadFrom(valueOperation.Operands[0], address))
                {
                    return finish({ .Selected = instruction(x86::Inst::kIdNot, { place->Access }), .Stored = place, .StoredSize = static_cast<std::int32_t>(width / 8), .Uses = { address, value } });
                }
                const std::optional<Operand> source = operandOf(value, width, true, false);
                if (!source)
                {
                    return false;
                }
                return finish({ .Selected = instruction(x86::Inst::kIdMov, { place->Access, *source }), .Stored = place, .StoredSize = static_cast<std::int32_t>(width / 8), .Uses = { address, value } });
            }

            // MOVSS and MOVUPS: an XMM register's low single, or all of it, stored.
            bool storeVector(std::uint32_t index)
            {
                const Operation& operation = m_Ops[index];
                const std::uint32_t value = operation.Operands[1];
                const bool whole = operation.DataType == Type::V128;
                const std::uint32_t bytes = whole ? 16 : 4;
                const std::optional<Operand> source = vectorOperandOf(value, bytes);
                const std::optional<Memory> place = memoryOf(operation.Operands[0], bytes);
                if (!source || !place)
                {
                    return false;
                }
                const InstId id = whole ? x86::Inst::kIdMovups : x86::Inst::kIdMovss;
                Instruction selected{ .Selected = instruction(id, { place->Access, *source }), .Stored = place, .StoredSize = static_cast<std::int32_t>(bytes), .Uses = { operation.Operands[0], value } };
                if (place->Borrowed)
                {
                    selected.Released.push_back(*place->Borrowed);
                }
                return finish(std::move(selected));
            }

            // The end of the instruction.
            bool end(const Operation& operation)
            {
                if (m_Group.Kind != Form::None && !m_Produced && !produceFlags())
                {
                    return false;
                }
                const std::uint32_t taken = bil::info(operation.Code).OperandCount != 0 ? operation.Operands[0] : Nothing;
                if (!loadsBefore({ taken }))
                {
                    return false;
                }
                m_Ending.Code = operation.Code;
                m_Ending.Target = static_cast<Address>(operation.Immediate);
                m_Ending.Other = operation.Auxiliary;
                m_Ending.Immediate = operation.Immediate;
                m_Ending.Source = operation.Source;
                switch (operation.Code)
                {
                case Opcode::Branch: {
                    const std::optional<x86::CondCode> condition = conditionOf(operation.Operands[0]);
                    if (!condition || m_FlagsChanged)
                    {
                        return false;
                    }
                    m_Ending.Condition = *condition;
                    return true;
                }
                case Opcode::Indirect:
                case Opcode::CallIndirect:
                case Opcode::Return: {
                    const std::uint32_t target = operation.Operands[0];
                    if (isIn(target, x86::r14d, 32))
                    {
                        return finish({ .Uses = { target } });
                    }
                    const std::optional<Operand> source = operandOf(target, 32, true, true);
                    if (!source)
                    {
                        return false;
                    }
                    return finish({ .Selected = instruction(x86::Inst::kIdMov, { x86::r14d, *source }), .Uses = { target }, .Released = lent() });
                }
                case Opcode::Stop: {
                    const auto reason = static_cast<StopReason>(operation.Immediate);
                    return reason != StopReason::UnsupportedInstruction && reason != StopReason::UndecodableInstruction;
                }
                default:
                    return true;
                }
            }

            const bil::Block& m_Block;
            const std::vector<Operation>& m_Ops;
            bool m_Based;
            std::uint32_t m_At = 0;
            // Per value: its uses still to come, where it is, and for a getstate of a guest
            // register, which write of it it reads after.
            std::vector<std::uint32_t> m_Remaining;
            std::vector<Location> m_Location;
            std::vector<std::uint32_t> m_ReadVersion;
            // Per setstate of a guest register: how many there are up to it.
            std::vector<std::uint32_t> m_WriteVersion;
            // Per operation: a setstate done early, where its value was computed; a flag setstate
            // the group's host instruction does.
            std::vector<bool> m_Done;
            std::vector<bool> m_Covered;
            // How many setstates of each guest register the selected code has done.
            std::array<std::uint32_t, RegisterCount> m_Version{};
            std::uint32_t m_Busy = 0;
            Group m_Group;
            bool m_Produced = false;
            // Whether a selected instruction has changed the guest's flags.
            bool m_FlagsChanged = false;
            // The setstates of TOP and tags that enter MMX taken, and whether an MMX
            // instruction is selected, which enters it.
            std::uint32_t m_EntersMMX = 0;
            bool m_SelectedMMX = false;
            std::vector<Step> m_Steps;
            Ending m_Ending;
            // Address registers memory operands borrow, by the depth of materialize they were
            // chosen at.
            std::vector<std::pair<std::uint32_t, x86::Gp>> m_Lent;
            std::uint32_t m_Depth = 0;
        };
    }

    namespace
    {
        // A string instruction, lifted whole, as the host's own: through ESI and EDI, which
        // with based addressing get the base for it, and ECX, a repeated one in one
        // instruction rather than a pass per element. What it stores is marked as one
        // range.
        std::optional<Outcome> selectString(Translation& translation, const bil::Block& block, Address next, bool continues)
        {
            const std::optional<lift::StringMatch> match = lift::matchString(block, next);
            if (!match)
            {
                return std::nullopt;
            }
            x86::Assembler& a = translation.assembler();
            const bool based = translation.based();
            const StringForm& form = stringFormOf(match->Operation);
            const std::int32_t size = static_cast<std::int32_t>(match->Size);
            const bool stores = match->Operation == lift::StringOperation::Move || match->Operation == lift::StringOperation::Store;
            const bool repeated = match->Repeat != lift::StringRepeat::None;
            const auto index = [&](const x86::Gp& reg)
            {
                return based ? reg.r64() : reg.r32();
            };
            const auto operand = [&](StringOperand which) -> Operand
            {
                switch (which)
                {
                case StringOperand::Source:
                    return x86::ptr(index(x86::esi), 0, static_cast<std::uint32_t>(size));
                case StringOperand::Destination:
                    return x86::ptr(index(x86::edi), 0, static_cast<std::uint32_t>(size));
                default:
                    return AccumulatorRegister[std::countr_zero(match->Size)];
                }
            };
            InstOptions options = InstOptions::kNone;
            if (match->Repeat == lift::StringRepeat::WhileNotEqual)
            {
                options = InstOptions::kX86_Repne;
            }
            else if (repeated)
            {
                options = InstOptions::kX86_Rep;
            }
            const x86::Gp counter = index(x86::ecx);
            const std::array<Operand, 2> operands = { operand(form.First), operand(form.Second) };
            BaseInst checked(form.Id, options);
            if (repeated)
            {
                checked = BaseInst(form.Id, options, counter);
            }
            if (InstAPI::validate(Arch::kX64, checked, operands.data(), operands.size()) != asmjit::Error::kOk)
            {
                return std::nullopt;
            }
            std::array<x86::Gp, 2> rebased{};
            std::size_t rebasedCount = 0;
            for (const StringOperand which : { form.First, form.Second })
            {
                if (which != StringOperand::Accumulator)
                {
                    rebased[rebasedCount++] = which == StringOperand::Source ? x86::esi : x86::edi;
                }
            }
            if (stores && repeated)
            {
                translation.prepareRange(x86::edi);
            }
            else if (stores)
            {
                translation.preparePages(x86::ptr(x86::edi), size);
            }
            if (based)
            {
                for (std::size_t i = 0; i < rebasedCount; i++)
                {
                    a.lea(rebased[i].r64(), x86::ptr(rebased[i].r64(), x86::r12));
                }
            }
            if (match->Repeat == lift::StringRepeat::WhileNotEqual)
            {
                a.repne();
            }
            else if (repeated)
            {
                a.rep();
            }
            a.emit_op_array(form.Id, operands.data(), operands.size());
            // The base's low half is zero, so the low half is the guest's address.
            if (based)
            {
                for (std::size_t i = 0; i < rebasedCount; i++)
                {
                    a.mov(rebased[i].r32(), rebased[i].r32());
                }
            }
            if (stores && repeated)
            {
                translation.markRange(x86::edi, size);
            }
            else if (stores)
            {
                translation.markPages(size);
            }
            if (continues)
            {
                return Outcome::Continue;
            }
            translation.jump(next);
            return Outcome::EndBlock;
        }
    }

    std::optional<Outcome> selectInstruction(Translation& translation, const bil::Block& block, Address next, bool continues)
    {
        if (const std::optional<Outcome> outcome = selectString(translation, block, next, continues))
        {
            return outcome;
        }
        Selector selector(block, translation.based());
        bool planned = false;
        if (const std::optional<lift::WideMatch> wide = lift::matchWide(block, next))
        {
            planned = selector.planWide(*wide);
        }
        else if (const std::optional<lift::X87Match> x87 = lift::matchX87(block, next))
        {
            planned = selector.planX87(*x87);
        }
        else
        {
            planned = selector.plan();
        }
        if (!planned)
        {
            return std::nullopt;
        }
        return selector.emit(translation, next, continues);
    }
}
