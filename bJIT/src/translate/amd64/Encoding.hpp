#pragma once

#include <Zydis/Zydis.h>

#include <cstdint>
#include <initializer_list>

// The guest's instructions re-encoded for the host with Zydis' encoder: requests built from
// operands, and the guest's stack pointer put where translated code keeps it.
namespace bjit::amd64translation
{
    // The segment prefixes a guest instruction may carry, which the host's flat memory
    // has no use for.
    constexpr ZyanU64 SegmentPrefixes = ZYDIS_ATTRIB_HAS_SEGMENT | ZYDIS_ATTRIB_HAS_SEGMENT_CS | ZYDIS_ATTRIB_HAS_SEGMENT_SS | ZYDIS_ATTRIB_HAS_SEGMENT_DS | ZYDIS_ATTRIB_HAS_SEGMENT_ES | ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS;

    // Puts the guest's stack pointer where translated code keeps it, in R9: as a
    // register in its sizes, and as a memory operand's base, whose low half is ESP.
    void renameStackPointer(ZydisEncoderRequest& encoderRequest);

    ZydisEncoderOperand registerOperand(ZydisRegister reg);

    ZydisEncoderOperand immediateOperand(std::int64_t value);

    // A request for 64-bit mode of mnemonic with operands.
    ZydisEncoderRequest request(ZydisMnemonic mnemonic, std::initializer_list<ZydisEncoderOperand> operands);
}
