#pragma once

#include "support/AddressMap.hpp"

#include <bjit/HostCall.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace bjit
{
    struct HostBinding
    {
        HostFunction Function;
        CallingConvention Convention;
        // Stack arguments the callee removes; ignored for cdecl.
        std::uint32_t ArgumentCount;
    };

    // The title addresses that call host functions instead of title code.
    //
    // Thread-safe; find takes no lock. A binding is never freed, also once unbound or
    // replaced, so that a thread still in its call, or holding it from find, is safe.
    // Bindings change rarely, so what they keep is small.
    class HostBindings
    {
    public:
        void bind(Address address, HostBinding binding);
        // Returns whether a binding was removed.
        bool unbind(Address address);

        const HostBinding* find(Address address) const noexcept;

        bool contains(Address address) const noexcept
        {
            return find(address) != nullptr;
        }

    private:
        struct Entry
        {
            Address Key;
            HostBinding Binding;
        };

        static Address keyOf(const Entry& entry) noexcept
        {
            return entry.Key;
        }

        std::mutex m_Mutex;
        AddressMap<Entry, &HostBindings::keyOf> m_Index;
        // Every binding ever made.
        std::vector<std::unique_ptr<Entry>> m_Entries;
    };
}
