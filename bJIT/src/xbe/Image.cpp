#include "xbe/Image.hpp"

#include <algorithm>
#include <cstring>
#include <format>

namespace bjit::xbe
{
    namespace
    {
        /// Rounds a value up to a multiple of an alignment.
        ///
        /// @param value The value.
        /// @param alignment The alignment, not zero.
        /// @return The smallest multiple of @p alignment not below @p value.
        std::size_t AlignUp(std::size_t value, std::size_t alignment) noexcept
        {
            return (value + alignment - 1) / alignment * alignment;
        }
    }

    Result<Image> Image::Map(File file)
    {
        const std::size_t granularity = guest::Reservation::GetGranularity();
        if (granularity % PageSize != 0)
        {
            return fail(ErrorCode::UnsupportedImage, std::format("host page size {:#x} is not a multiple of 4 KB", granularity));
        }
        auto reservation = guest::Reservation::Reserve(file.GetBaseAddress(), AlignUp(file.GetImageSize(), std::max<std::size_t>(granularity, PageSize)));
        if (!reservation)
        {
            return std::unexpected(std::move(reservation.error()));
        }

        Image image(std::move(file), std::move(*reservation));
        const File& placed = image.GetFile();
        const std::span<const std::byte> headers = placed.GetHeaderData();
        if (auto result = image.RetainPages(placed.GetBaseAddress(), headers.size()); !result)
        {
            return std::unexpected(std::move(result.error()));
        }
        std::memcpy(guest::ToPointer<void>(placed.GetBaseAddress()), headers.data(), headers.size());
        guest::WriteMarks::Note(placed.GetBaseAddress(), static_cast<std::uint32_t>(headers.size()));

        for (std::size_t i = 0; i < placed.GetSections().size(); i++)
        {
            if (placed.GetSections()[i].Has(SectionFlags::Preload))
            {
                if (auto result = image.LoadSection(i); !result)
                {
                    return std::unexpected(std::move(result.error()));
                }
            }
        }
        return image;
    }

    Image::Image(File placedFile, guest::Reservation placedRange) :
        file(std::make_unique<const File>(std::move(placedFile))),
        reservation(std::move(placedRange)),
        pageReferences(AlignUp(file->GetImageSize(), PageSize) / PageSize),
        sectionLoaded(std::make_unique<std::atomic<bool>[]>(file->GetSections().size()))
    {
    }

    bool Image::IsKernelImportSlot(guest::Address address) const noexcept
    {
        return std::ranges::any_of(file->GetKernelImports(), [&](const KernelImport& import)
        {
            return import.Slot == address;
        });
    }

    std::size_t Image::GetReadableBytes(guest::Address address) const noexcept
    {
        const std::span<const Section> sections = file->GetSections();
        for (std::size_t i = 0; i < sections.size(); i++)
        {
            const Section& section = sections[i];
            if (address >= section.VirtualAddress && address - section.VirtualAddress < section.VirtualSize && sectionLoaded[i].load(std::memory_order_acquire))
            {
                return section.VirtualAddress + section.VirtualSize - address;
            }
        }
        return 0;
    }

    Result<void> Image::LoadSection(std::size_t index)
    {
        if (IsSectionLoaded(index))
        {
            return {};
        }
        const Section& section = file->GetSections()[index];
        if (auto result = RetainPages(section.VirtualAddress, section.VirtualSize); !result)
        {
            return result;
        }
        // A shared page may still hold an earlier load of this section, so clear the tail too.
        const std::span<const std::byte> data = file->GetSectionData(index);
        std::memcpy(guest::ToPointer<void>(section.VirtualAddress), data.data(), data.size());
        std::memset(guest::ToPointer<std::byte>(section.VirtualAddress) + data.size(), 0, section.VirtualSize - data.size());
        guest::WriteMarks::Note(section.VirtualAddress, section.VirtualSize);
        // Published after the data, so that translation never reads a half-loaded section.
        sectionLoaded[index].store(true, std::memory_order_release);
        return {};
    }

    void Image::UnloadSection(std::size_t index)
    {
        if (!IsSectionLoaded(index))
        {
            return;
        }
        const Section& section = file->GetSections()[index];
        sectionLoaded[index].store(false, std::memory_order_release);
        ReleasePages(section.VirtualAddress, section.VirtualSize);
    }

    Result<void> Image::RetainPages(guest::Address address, std::size_t size)
    {
        if (size == 0)
        {
            return {};
        }
        const std::size_t first = (address - file->GetBaseAddress()) / PageSize;
        const std::size_t last = (address - file->GetBaseAddress() + size - 1) / PageSize;
        // Commit runs of pages that nothing references yet.
        for (std::size_t page = first; page <= last;)
        {
            if (pageReferences[page] != 0)
            {
                page++;
                continue;
            }
            std::size_t end = page;
            while (end <= last && pageReferences[end] == 0)
            {
                end++;
            }
            const guest::Address start = file->GetBaseAddress() + guest::Address(page * PageSize);
            if (auto result = reservation.Commit(start, (end - page) * PageSize); !result)
            {
                return result;
            }
            page = end;
        }
        for (std::size_t page = first; page <= last; page++)
        {
            pageReferences[page]++;
        }
        return {};
    }

    void Image::ReleasePages(guest::Address address, std::size_t size)
    {
        if (size == 0)
        {
            return;
        }
        const std::size_t first = (address - file->GetBaseAddress()) / PageSize;
        const std::size_t last = (address - file->GetBaseAddress() + size - 1) / PageSize;
        for (std::size_t page = first; page <= last; page++)
        {
            if (--pageReferences[page] == 0)
            {
                reservation.Decommit(file->GetBaseAddress() + guest::Address(page * PageSize), PageSize);
            }
        }
    }
}
