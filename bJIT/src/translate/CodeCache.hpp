#pragma once

#include <bjit/Memory.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bjit
{
    // The translation of one block of title code, entered at its first instruction.
    struct TranslatedBlock
    {
        Address Entry;
        std::uintptr_t HostStart;
        std::size_t HostSize;
        // Host code offset and title address of each translated instruction, in order.
        std::vector<std::pair<std::uint32_t, Address>> Instructions;
    };

    // Maps title addresses to their translations, and host code back to title addresses.
    //
    // The fault handler reads it, so it must not change while translated code runs: blocks
    // are only added between executions.
    class CodeCache
    {
    public:
        const TranslatedBlock* find(Address entry) const noexcept;
        const TranslatedBlock& insert(TranslatedBlock block);

        // The title instruction whose translation contains host address pc, if any.
        std::optional<Address> titleAddressAt(std::uintptr_t pc) const noexcept;

    private:
        std::unordered_map<Address, std::unique_ptr<TranslatedBlock>> m_Blocks;
        std::map<std::uintptr_t, const TranslatedBlock*> m_ByHostAddress;
    };
}
