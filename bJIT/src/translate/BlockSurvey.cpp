#include "translate/BlockSurvey.hpp"

#include "bil/Block.hpp"
#include "execute/ThreadContext.hpp"
#include "translate/Translator.hpp"
#if !defined(__aarch64__) && !defined(_M_ARM64)
#include "translate/amd64/EmittedInstruction.hpp"
#endif

#include <bjit/Throughput.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace bjit
{
    namespace
    {
        // What was translated since before.
        SurveyedTime since(const TranslationThroughput& before)
        {
            const TranslationThroughput after = translationThroughput();
            SurveyedTime time{ .Nanoseconds = after.Nanoseconds - before.Nanoseconds, .StageNanoseconds = {} };
            for (std::size_t stage = 0; stage < TranslationStageCount; stage++)
            {
                time.StageNanoseconds[stage] = after.StageNanoseconds[stage] - before.StageNanoseconds[stage];
            }
            return time;
        }

        std::uint32_t bytesOf(const TranslatedBlock& block)
        {
            return static_cast<std::uint32_t>(block.HostSize + (block.HostStart - block.IndirectStart));
        }

        std::vector<std::uint8_t> codeOf(const TranslatedBlock& block)
        {
            const auto* start = reinterpret_cast<const std::uint8_t*>(block.IndirectStart);
            return { start, start + bytesOf(block) };
        }

        // Where the block's code, but its data, has an x87 or MMX instruction: amd64's
        // emitted code has none. aarch64 has neither.
        std::optional<std::uint32_t> x87Of(const std::vector<std::uint8_t>& code, std::uint32_t dataSize)
        {
#if !defined(__aarch64__) && !defined(_M_ARM64)
            const std::optional<std::size_t> found = amd64translation::firstX87OrMMX(std::span(code).first(code.size() - dataSize));
            return found ? std::optional(static_cast<std::uint32_t>(*found)) : std::nullopt;
#else
            static_cast<void>(code);
            static_cast<void>(dataSize);
            return std::nullopt;
#endif
        }

        // Where the block's code goes on that it names.
        std::vector<Address> successorsOf(const bil::Block& code)
        {
            std::vector<Address> found;
            for (const bil::Operation& operation : code.Operations)
            {
                switch (operation.Code)
                {
                case bil::Opcode::Jump:
                case bil::Opcode::Exit:
                case bil::Opcode::ExitIf:
                    found.push_back(static_cast<Address>(operation.Immediate));
                    break;
                case bil::Opcode::Branch:
                case bil::Opcode::Call:
                    found.push_back(static_cast<Address>(operation.Immediate));
                    found.push_back(operation.Auxiliary);
                    break;
                case bil::Opcode::CallIndirect:
                    found.push_back(operation.Auxiliary);
                    break;
                default:
                    break;
                }
            }
            std::ranges::sort(found);
            const auto [first, last] = std::ranges::unique(found);
            found.erase(first, last);
            return found;
        }
    }

    Result<BlockSurvey> surveyBlock(const Translator& translator, Address entry)
    {
        BlockSurvey survey{ .Entry = entry, .Instructions = {}, .Successors = {}, .Lowered = {}, .Direct = {} };
        bil::Block kept;
        auto lifted = translator.lift(entry, false, &kept);
        if (!lifted)
        {
            return std::unexpected(std::move(lifted.error()));
        }
        if (!*lifted)
        {
            return fail(ErrorCode::InvalidArgument, std::format("{:#x} is not loaded guest code", entry));
        }
        survey.Successors = successorsOf(kept);

        TranslationThroughput before = translationThroughput();
        // Assuming the x87 as a thread starts where the block is entered: the stack empty,
        // the control word the initial one.
        auto lowered = translator.lower(entry, false, &survey.Lowered, X87State{ .Top = 0, .Tags = 0, .Control = InitialFPUControl });
        survey.Lowered.Time = since(before);
        if (!lowered || !*lowered)
        {
            survey.Lowered.Failure = lowered ? "no block" : lowered.error().Message;
        }
        else
        {
            survey.Lowered.InstructionCount = static_cast<std::uint32_t>((*lowered)->Instructions.size());
            survey.Lowered.Last = (*lowered)->Instructions.empty() ? entry : (*lowered)->Instructions.back().second;
            survey.Lowered.Code = codeOf(**lowered);
            survey.Lowered.X87At = x87Of(survey.Lowered.Code, (*lowered)->DataSize);
            translator.discard((*lowered)->HostStart);
        }

        before = translationThroughput();
        auto direct = translator.translate(entry, TranslationOptions{});
        survey.Direct.Time = since(before);
        if (!direct || !*direct)
        {
            survey.Direct.Failure = direct ? "no block" : direct.error().Message;
            return survey;
        }
        const TranslatedBlock& block = **direct;
        survey.Direct.Bytes = bytesOf(block);
        survey.Direct.EntryBytes = static_cast<std::uint32_t>(block.HostStart - block.IndirectStart);
        survey.Direct.Code = codeOf(block);
        survey.Direct.X87At = x87Of(survey.Direct.Code, block.DataSize);
        survey.Instructions.reserve(block.Instructions.size());
        for (std::size_t index = 0; index < block.Instructions.size(); index++)
        {
            const auto [offset, address] = block.Instructions[index];
            const std::uint32_t end = index + 1 < block.Instructions.size() ? block.Instructions[index + 1].first : static_cast<std::uint32_t>(block.HostSize);
            survey.Instructions.push_back({ .At = address, .Length = 0, .Text = translator.describe(address), .DirectBytes = end - offset });
        }
        for (std::size_t index = 0; index < survey.Instructions.size(); index++)
        {
            const Address next = index + 1 < survey.Instructions.size() ? survey.Instructions[index + 1].At : 0;
            survey.Instructions[index].Length = next > survey.Instructions[index].At ? next - survey.Instructions[index].At : 0;
        }
        translator.discard(block.HostStart);
        return survey;
    }
}
