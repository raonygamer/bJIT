#include "xbe/ImageMapping.hpp"

#include <algorithm>
#include <cstring>
#include <format>

namespace bjit
{
    namespace
    {
        std::size_t alignUp(std::size_t value, std::size_t alignment) noexcept
        {
            return (value + alignment - 1) / alignment * alignment;
        }
    }

    Result<ImageMapping> ImageMapping::map(const XBEImage& image)
    {
        const std::size_t granularity = AddressReservation::granularity();
        if (granularity % PageSize != 0)
        {
            return fail(ErrorCode::UnsupportedImage, std::format("host page size {:#x} is not a multiple of 4 KB", granularity));
        }
        auto reservation = AddressReservation::reserve(image.baseAddress(), alignUp(image.imageSize(), std::max<std::size_t>(granularity, PageSize)));
        if (!reservation)
        {
            return std::unexpected(std::move(reservation.error()));
        }

        ImageMapping mapping(image, std::move(*reservation));
        const std::span<const std::byte> headers = image.headerData();
        if (auto result = mapping.retainPages(image.baseAddress(), headers.size()); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        std::memcpy(toPointer<void>(image.baseAddress()), headers.data(), headers.size());
        GuestWrites::note(image.baseAddress(), static_cast<std::uint32_t>(headers.size()));

        for (std::size_t i = 0; i < image.sections().size(); i++)
        {
            if (image.sections()[i].has(XBESectionFlags::Preload))
            {
                if (auto result = mapping.loadSection(i); !result)
                {
                    return std::unexpected(std::move(result.error()));
                }
            }
        }
        return mapping;
    }

    ImageMapping::ImageMapping(const XBEImage& image, AddressReservation reservation) :
        m_Image(&image),
        m_Reservation(std::move(reservation)),
        m_PageReferences(alignUp(image.imageSize(), PageSize) / PageSize),
        m_SectionLoaded(std::make_unique<std::atomic<bool>[]>(image.sections().size()))
    {
    }

    bool ImageMapping::isKernelImportSlot(Address address) const noexcept
    {
        return std::ranges::any_of(m_Image->kernelImports(), [&](const XBEKernelImport& import)
        {
            return import.Slot == address;
        });
    }

    std::size_t ImageMapping::readableBytes(Address address) const noexcept
    {
        const std::span<const XBESection> sections = m_Image->sections();
        for (std::size_t i = 0; i < sections.size(); i++)
        {
            const XBESection& section = sections[i];
            if (address >= section.VirtualAddress && address - section.VirtualAddress < section.VirtualSize && m_SectionLoaded[i].load(std::memory_order_acquire))
            {
                return section.VirtualAddress + section.VirtualSize - address;
            }
        }
        return 0;
    }

    Result<void> ImageMapping::loadSection(std::size_t index)
    {
        if (isSectionLoaded(index))
        {
            return {};
        }
        const XBESection& section = m_Image->sections()[index];
        if (auto result = retainPages(section.VirtualAddress, section.VirtualSize); !result)
        {
            return result;
        }
        // A shared page may still hold an earlier load of this section, so clear the tail too.
        const std::span<const std::byte> data = m_Image->sectionData(index);
        std::memcpy(toPointer<void>(section.VirtualAddress), data.data(), data.size());
        std::memset(toPointer<std::byte>(section.VirtualAddress) + data.size(), 0, section.VirtualSize - data.size());
        GuestWrites::note(section.VirtualAddress, section.VirtualSize);
        // Published after the data, so that translation never reads a half-loaded section.
        m_SectionLoaded[index].store(true, std::memory_order_release);
        return {};
    }

    void ImageMapping::unloadSection(std::size_t index)
    {
        if (!isSectionLoaded(index))
        {
            return;
        }
        const XBESection& section = m_Image->sections()[index];
        m_SectionLoaded[index].store(false, std::memory_order_release);
        releasePages(section.VirtualAddress, section.VirtualSize);
    }

    Result<void> ImageMapping::retainPages(Address address, std::size_t size)
    {
        if (size == 0)
        {
            return {};
        }
        const std::size_t first = (address - m_Image->baseAddress()) / PageSize;
        const std::size_t last = (address - m_Image->baseAddress() + size - 1) / PageSize;
        // Commit runs of pages that nothing references yet.
        for (std::size_t page = first; page <= last;)
        {
            if (m_PageReferences[page] != 0)
            {
                page++;
                continue;
            }
            std::size_t end = page;
            while (end <= last && m_PageReferences[end] == 0)
            {
                end++;
            }
            const Address start = m_Image->baseAddress() + Address(page * PageSize);
            if (auto result = m_Reservation.commit(start, (end - page) * PageSize); !result)
            {
                return result;
            }
            page = end;
        }
        for (std::size_t page = first; page <= last; page++)
        {
            m_PageReferences[page]++;
        }
        return {};
    }

    void ImageMapping::releasePages(Address address, std::size_t size)
    {
        if (size == 0)
        {
            return;
        }
        const std::size_t first = (address - m_Image->baseAddress()) / PageSize;
        const std::size_t last = (address - m_Image->baseAddress() + size - 1) / PageSize;
        for (std::size_t page = first; page <= last; page++)
        {
            if (--m_PageReferences[page] == 0)
            {
                m_Reservation.decommit(m_Image->baseAddress() + Address(page * PageSize), PageSize);
            }
        }
    }
}
