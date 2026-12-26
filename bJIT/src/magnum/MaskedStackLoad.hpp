#pragma once

#include <bjit/magnum/T1.hpp>

namespace bjit::magnum
{
    /// Reads only the low word of a stack argument when the next AND discards every
    /// other bit. The AND stays in place so it produces exactly the guest's flags.
    ///
    /// @note BLACK uses dword-aligned argument slots. At 0xA35A6, 0xA3F09 and 0xA3FD5
    ///       the runtime pushes a register, stores the x87 control word in the low half,
    ///       then calls the helper at 0xA6EF9. Its load of [ESP+4] would otherwise have to
    ///       wait for both stores. A naturally aligned argument lies on a single page.
    class MaskedStackLoad final : public GuestPass
    {
    public:
        /// @return The pass name used in translation dumps.
        std::string_view GetName() const noexcept override;

        /// Narrows eligible MOV loads to MOVZX without changing any stores.
        /// @param block The instructions of one guest block, in execution order.
        /// @return The number of loads changed.
        std::uint32_t Run(std::vector<translate::DecodedInstruction>& block) const override;
    };
}
