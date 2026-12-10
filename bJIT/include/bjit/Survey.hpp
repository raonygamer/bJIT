#pragma once

#include <bjit/Memory.hpp>
#include <bjit/Throughput.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bjit
{
    // Where a surveyed host instruction comes from no operation of the block's: the
    // lowering's own code at its edges.
    inline constexpr std::uint32_t NoSurveyedOperation = 0xFFFFFFFFu;

    // A guest instruction of a surveyed block.
    struct SurveyedInstruction
    {
        Address At = 0;
        std::uint32_t Length = 0;
        // In Intel syntax.
        std::string Text;
        // The direct translation's bytes for it, from its offset to the next one's.
        std::uint32_t DirectBytes = 0;
    };

    // An operation of the bIL a block was lowered from.
    struct SurveyedOperation
    {
        // As bIL prints it, without its value's name.
        std::string Text;
        // The form that took it; empty where none did, as nothing reads it.
        std::string_view Form;
        // The guest instruction it was lifted from.
        Address Source = 0;
    };

    // A host instruction of a block's lowering.
    struct SurveyedHostInstruction
    {
        // As the lowering's printer writes it.
        std::string Text;
        std::uint32_t Bytes = 0;
        // Its operation, in SurveyedLowering::Operations, or NoSurveyedOperation.
        std::uint32_t Operation = NoSurveyedOperation;
    };

    // How long a block took to translate, whole and by stage.
    struct SurveyedTime
    {
        std::uint64_t Nanoseconds = 0;
        std::array<std::uint64_t, TranslationStageCount> StageNanoseconds{};
    };

    // A block's lowering.
    struct SurveyedLowering
    {
        // Empty where it lowered; why it did not otherwise.
        std::string Failure;
        // Its host code from where indirect branches enter it, and of that, the entry's
        // before the block's first instruction.
        std::uint32_t Bytes = 0;
        std::uint32_t EntryBytes = 0;
        // The frame made before the first host instruction, and the code after the last.
        std::uint32_t FrameBytes = 0;
        std::uint32_t LeaveBytes = 0;
        // The guest instructions it translated, and the last of them.
        std::uint32_t InstructionCount = 0;
        Address Last = 0;
        SurveyedTime Time;
        std::vector<SurveyedOperation> Operations;
        std::vector<SurveyedHostInstruction> HostInstructions;
        // Where it has the guest's x87 stack: "context", "passed", "stored" or "resident".
        std::string_view Residence;
        // Where it touches the stack and it is not resident: the operation that kept it
        // from that, as bIL prints it, and why.
        std::string Refusal;
        // Whether a form it took has the vendor's results in their last bits.
        bool Vendor = false;
        // Its host code, from where indirect branches enter it.
        std::vector<std::uint8_t> Code;
    };

    // A block's direct translation.
    struct SurveyedDirect
    {
        std::string Failure;
        std::uint32_t Bytes = 0;
        std::uint32_t EntryBytes = 0;
        SurveyedTime Time;
        // Its host code, from where indirect branches enter it.
        std::vector<std::uint8_t> Code;
    };

    // What one block of guest code is, lowered and translated directly: see
    // Recompiler::survey.
    struct BlockSurvey
    {
        Address Entry = 0;
        std::vector<SurveyedInstruction> Instructions;
        // Where it goes on that its code names: jumps', branches' and calls' targets, and
        // where calls return.
        std::vector<Address> Successors;
        SurveyedLowering Lowered;
        SurveyedDirect Direct;
    };
}
