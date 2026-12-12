#pragma once

#include <cstdint>
#include <optional>

namespace bjit::magnum
{
    // A counter of a block's entries: its slot, and its address as a displacement from
    // translate::amd64::marks::Map, through which translated code reaches it.
    struct EntryCounter
    {
        std::uint32_t Slot;
        std::int32_t Displacement;
    };

    // How often blocks translated for Mode::InBackground were entered. Each such block adds
    // one to its counter where it starts, with a load, an LEA and a store, which leave the
    // flags alone; threads entering it at once may lose counts, which only delays its
    // optimization. The counters are static, next to guest::WriteMarks' map, so that translated
    // code reaches them from the register that holds the map.
    //
    // For the one guest::Machine that runs a guest: reset clears them for it.
    class EntryCounterTable
    {
    public:
        static constexpr std::uint32_t Capacity = std::uint32_t{ 1 } << 18;

        // Clears every counter and makes every slot free. Called while no translated code
        // counts.
        static void reset() noexcept;
        // A free counter, or none once all are taken or where the counters are out of reach
        // of the map.
        static std::optional<EntryCounter> take() noexcept;
        static std::uint32_t read(std::uint32_t slot) noexcept;
    };
}
