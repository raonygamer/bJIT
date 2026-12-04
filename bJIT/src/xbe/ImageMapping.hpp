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
    // preloaded sections are mapped at once, other sections when the title loads them.
    // Sections can share their first and last pages, so pages are reference counted.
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

        bool isSectionLoaded(std::size_t index) const noexcept
        {
            return m_SectionLoaded[index].load(std::memory_order_acquire);
        }

    private:
        static constexpr std::uint32_t s_PageSize = 0x1000;

        ImageMapping(const XBEImage& image, AddressReservation reservation);

        Result<void> retainPages(Address address, std::size_t size);
        void releasePages(Address address, std::size_t size);

        const XBEImage* m_Image;
        AddressReservation m_Reservation;
        std::vector<std::uint32_t> m_PageReferences;
        std::unique_ptr<std::atomic<bool>[]> m_SectionLoaded;
    };
}
