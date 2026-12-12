#pragma once

#include "guest/Reservation.hpp"

#include <bjit/xbe/File.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace bjit::xbe
{
    /// An executable placed in guest memory at its base address, as the Xbox kernel places
    /// it: the headers and preloaded sections at once, the other sections when the guest
    /// loads them.
    ///
    /// It reserves the image's whole range when it is made, and commits pages as sections
    /// load. Sections may share their first and last pages with their neighbours, as
    /// BLACK's .text and DSOUND share the page at 0x217000, so each guest page is reference
    /// counted: committed while a loaded section uses it, decommitted once none does.
    ///
    /// @note Loading and unloading must be serialized by the owner. Whether a section is
    ///       loaded may be read at any time: translation reads it without locking.
    class Image
    {
    public:
        /// Places an executable in guest memory with its headers and preloaded sections.
        ///
        /// @param file The executable, which the Image keeps.
        /// @return The Image, or the reservation's error where the image's range is not
        ///         free, or UnsupportedImage where the host's pages are not a multiple of
        ///         4 KB.
        static Result<Image> Map(File file);

        /// @return The executable placed.
        const File& GetFile() const noexcept
        {
            return *file;
        }

        /// Loads a section: commits its pages, copies its data and zero-fills the rest. Does
        /// nothing where it is loaded.
        ///
        /// @param index The section's index in File::GetSections.
        /// @return Nothing, or the reservation's error where its pages cannot be committed.
        Result<void> LoadSection(std::size_t index);

        /// Unloads a section, decommitting the pages no other loaded section uses. Does
        /// nothing where it is not loaded.
        ///
        /// @param index The section's index in File::GetSections.
        void UnloadSection(std::size_t index);

        /// How many bytes from a guest address on belong to the loaded section it is in.
        ///
        /// @param address The guest address.
        /// @return The bytes up to the section's end, or 0 where no loaded section has it.
        std::size_t GetReadableBytes(guest::Address address) const noexcept;

        /// Whether a guest address is an entry of the kernel thunk table, which holds what
        /// its import is bound to.
        ///
        /// @param address The guest address.
        /// @return True where it is the Slot of one of File::GetKernelImports.
        bool IsKernelImportSlot(guest::Address address) const noexcept;

        /// Whether a section is loaded.
        ///
        /// @param index The section's index in File::GetSections.
        /// @return True from when its data is in place until it is unloaded.
        bool IsSectionLoaded(std::size_t index) const noexcept
        {
            return sectionLoaded[index].load(std::memory_order_acquire);
        }

    private:
        /// The size of a guest page, which the reservation maps onto the host's.
        static constexpr std::uint32_t PageSize = guest::PageSize;

        /// Takes the executable and its reserved range, with nothing loaded.
        ///
        /// @param placedFile The executable.
        /// @param placedRange The range it is placed in.
        Image(File placedFile, guest::Reservation placedRange);

        /// Adds a reference to each guest page of a range, committing those that had none.
        ///
        /// @param address The range's guest address.
        /// @param size Its size.
        /// @return Nothing, or the reservation's error where pages cannot be committed.
        Result<void> RetainPages(guest::Address address, std::size_t size);

        /// Removes a reference from each guest page of a range, decommitting those left
        /// with none.
        ///
        /// @param address The range's guest address.
        /// @param size Its size.
        void ReleasePages(guest::Address address, std::size_t size);

        /// The executable, behind a pointer so that it stays in place when the Image moves.
        std::unique_ptr<const File> file;
        /// The image's range.
        guest::Reservation reservation;
        /// How many loaded sections, or the headers, use each guest page of the range.
        std::vector<std::uint32_t> pageReferences;
        /// Whether each section is loaded; set once its data is in place.
        std::unique_ptr<std::atomic<bool>[]> sectionLoaded;
    };
}
