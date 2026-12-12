#pragma once

#include "memory/AddressReservation.hpp"

#include <bjit/xbe/XBEImage.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace bjit
{
    // Places an XBE image at its base address, as the Xbox kernel does: the headers and
    // preloaded sections are mapped at once, other sections when the guest loads them.
    // Sections can share their first and last pages, so pages are reference counted, as
    // guest pages: the reservation keeps the host's committed while any of theirs is.
    //
    // Loading and unloading must be serialized by the owner. Reading which sections are
    // loaded is safe at any time: translation does so on every instruction without locking.
    class ImageMapping
    {
    public:
        // The image must outlive the mapping.
        static Result<ImageMapping> map(const XBEImage& image);

        Result<void> loadSection(std::size_t index);
        void unloadSection(std::size_t index);

        // How many bytes from address on belong to loaded sections; 0 when it is not loaded.
        std::size_t readableBytes(Address address) const noexcept;
        // Whether address is a slot of the kernel thunk table, which holds what the import
        // is bound to once the guest is loaded.
        bool isKernelImportSlot(Address address) const noexcept;

        bool isSectionLoaded(std::size_t index) const noexcept
        {
            return m_SectionLoaded[index].load(std::memory_order_acquire);
        }

    private:
        // The guest's pages, which the reservation maps onto the host's.
        static constexpr std::uint32_t PageSize = CommitMap::GuestPageSize;

        ImageMapping(const XBEImage& image, AddressReservation reservation);

        Result<void> retainPages(Address address, std::size_t size);
        void releasePages(Address address, std::size_t size);

        const XBEImage* m_Image;
        AddressReservation m_Reservation;
        std::vector<std::uint32_t> m_PageReferences;
        std::unique_ptr<std::atomic<bool>[]> m_SectionLoaded;
    };
}
