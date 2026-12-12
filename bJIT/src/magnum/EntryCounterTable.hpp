#pragma once

#include <cstdint>
#include <optional>

namespace bjit::magnum
{
    /// A counter of a block's entries: its slot, and its address as a displacement from
    /// translate::amd64::marks::Map, through which translated code reaches it.
    struct EntryCounter
    {
        std::uint32_t Slot;        ///< The counter's slot in the EntryCounterTable.
        std::int32_t Displacement; ///< The counter's address, less the map's.
    };

    /// How often blocks translated for Mode::InBackground were entered.
    ///
    /// Each such block adds one to its counter where it starts, with a load, an LEA and a
    /// store, which leave the flags alone; threads entering it at once may lose counts, which
    /// only delays its optimization. The counters are static, next to guest::WriteMarks' map,
    /// so that translated code reaches them from the register that holds the map.
    ///
    /// @note For the one guest::Machine that runs a guest: Reset() clears them for it.
    class EntryCounterTable
    {
    public:
        static constexpr std::uint32_t Capacity = std::uint32_t{ 1 } << 18; ///< Counters there are.

        /// Clears every counter and makes every slot free.
        ///
        /// @note Called while no translated code counts.
        static void Reset() noexcept;
        /// Takes a free counter for a block about to be translated.
        ///
        /// @return The counter, or none once all are taken or where the counter is out of
        ///         reach of the map, beyond a 32-bit displacement.
        static std::optional<EntryCounter> Take() noexcept;
        /// @param slot The slot of a counter Take() returned.
        /// @return How often the counter's block was entered so far.
        static std::uint32_t Read(std::uint32_t slot) noexcept;
    };
}
