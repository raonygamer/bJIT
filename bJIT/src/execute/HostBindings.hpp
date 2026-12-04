#pragma once

#include <bjit/HostCall.hpp>

#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <unordered_map>

namespace bjit
{
    struct HostBinding
    {
        HostFunction Function;
        CallingConvention Convention;
        // Stack arguments the callee removes; ignored for cdecl.
        std::uint32_t ArgumentCount;
    };

    // The title addresses that call host functions instead of title code. Thread-safe: a
    // call keeps its binding alive, so unbinding while a thread is in the call is safe.
    class HostBindings
    {
    public:
        void bind(Address address, HostBinding binding);
        // Returns whether a binding was removed.
        bool unbind(Address address);

        std::shared_ptr<const HostBinding> find(Address address) const;
        bool contains(Address address) const;

    private:
        mutable std::shared_mutex m_Mutex;
        std::unordered_map<Address, std::shared_ptr<const HostBinding>> m_Bindings;
    };
}
