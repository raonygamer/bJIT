#pragma once

#include <bjit/guest/Memory.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace bjit
{
    /// Finds values by guest address without locking, for lookups on every dispatch.
    ///
    /// Open addressing with linear probing; erased slots hold a marker, so that probes for
    /// other keys go past them.
    ///
    /// @note Readers take no lock. Writers serialize on the map's mutex. The map does not own
    /// its values: whoever inserts one keeps it alive for as long as a reader may still hold
    /// it, which for bJIT means for the life of the recompiler. Tables replaced by growth are
    /// kept too, since a reader may still be probing one.
    ///
    /// @tparam T The values' type.
    /// @tparam KeyOf Gives a value's guest address.
    template <class T, guest::Address (*KeyOf)(const T&)>
    class AddressMap
    {
    public:
        /// Makes an empty map with room for InitialCapacity values.
        AddressMap()
        {
            Publish(InitialCapacity);
        }

        AddressMap(const AddressMap&) = delete;
        AddressMap& operator=(const AddressMap&) = delete;

        /// Finds a value without locking, from any thread.
        ///
        /// @param key The guest address looked up.
        /// @return The value under @p key, or null for none.
        const T* Find(guest::Address key) const noexcept
        {
            const Table& published = *table.load(std::memory_order_acquire);
            for (std::size_t i = HashOf(key) & published.Mask;; i = (i + 1) & published.Mask)
            {
                const T* value = published.Slots[i].load(std::memory_order_acquire);
                if (value == nullptr)
                {
                    return nullptr;
                }
                if (value != GetErased() && KeyOf(*value) == key)
                {
                    return value;
                }
            }
        }

        /// Adds a value under its key, unless the key has one already.
        ///
        /// @param value The value, which must outlive the map's readers.
        /// @return The value the key has: the one it had already, or @p value.
        const T* Insert(const T& value)
        {
            std::scoped_lock lock(mutex);
            if (const T* existing = Find(KeyOf(value)))
            {
                return existing;
            }
            // Erased slots count as used: probes go on past them until a table is rebuilt.
            if ((used + 1) * 2 > current->Mask + 1)
            {
                Rebuild();
            }
            Place(*current, &value);
            count++;
            return &value;
        }

        /// Puts a value in place of the one its key has, with no moment in which the key has
        /// none. A reader may still be holding the value replaced.
        ///
        /// @param value The new value, which must outlive the map's readers.
        /// @return The value replaced, or null where the key had none, which leaves it without.
        const T* Replace(const T& value)
        {
            std::scoped_lock lock(mutex);
            Table& filling = *current;
            for (std::size_t i = HashOf(KeyOf(value)) & filling.Mask;; i = (i + 1) & filling.Mask)
            {
                const T* occupant = filling.Slots[i].load(std::memory_order_relaxed);
                if (occupant == nullptr)
                {
                    return nullptr;
                }
                if (occupant != GetErased() && KeyOf(*occupant) == KeyOf(value))
                {
                    filling.Slots[i].store(&value, std::memory_order_release);
                    return occupant;
                }
            }
        }

        /// Removes the value a key has. A reader may still be holding it.
        ///
        /// @param key The guest address whose value goes.
        /// @return The value removed, or null where the key had none.
        const T* Erase(guest::Address key)
        {
            std::scoped_lock lock(mutex);
            Table& filling = *current;
            for (std::size_t i = HashOf(key) & filling.Mask;; i = (i + 1) & filling.Mask)
            {
                const T* value = filling.Slots[i].load(std::memory_order_relaxed);
                if (value == nullptr)
                {
                    return nullptr;
                }
                if (value != GetErased() && KeyOf(*value) == key)
                {
                    filling.Slots[i].store(GetErased(), std::memory_order_release);
                    count--;
                    return value;
                }
            }
        }

    private:
        /// One generation of slots, a power of two of them.
        struct Table
        {
            std::size_t Mask;                               ///< The slot count less one.
            std::unique_ptr<std::atomic<const T*>[]> Slots; ///< Values, null or the erased marker.
        };

        /// The slots of the first table, and the fewest any table has.
        static constexpr std::size_t InitialCapacity = 4096;

        /// @return The marker an erased slot holds: an address no value has, never dereferenced.
        static const T* GetErased() noexcept
        {
            return reinterpret_cast<const T*>(alignof(T) > 1 ? 1 : 2);
        }

        /// Spreads nearby addresses, which code addresses are, by Fibonacci hashing.
        ///
        /// @param key The guest address hashed.
        /// @return The slot to probe first, before masking.
        static std::size_t HashOf(guest::Address key) noexcept
        {
            return static_cast<std::size_t>((static_cast<std::uint64_t>(key) * 0x9E3779B97F4A7C15ull) >> 32);
        }

        /// Puts a value in the first free or erased slot of its probe.
        ///
        /// @param destination The table filled, which has room.
        /// @param value The value, whose key the table does not have.
        void Place(Table& destination, const T* value)
        {
            for (std::size_t i = HashOf(KeyOf(*value)) & destination.Mask;; i = (i + 1) & destination.Mask)
            {
                const T* occupant = destination.Slots[i].load(std::memory_order_relaxed);
                if (occupant == nullptr)
                {
                    used++;
                    destination.Slots[i].store(value, std::memory_order_release);
                    return;
                }
                if (occupant == GetErased())
                {
                    destination.Slots[i].store(value, std::memory_order_release);
                    return;
                }
            }
        }

        /// Makes a new table with the values of the current one, without erased slots, and
        /// room to grow. Readers move to it when it is complete.
        void Rebuild()
        {
            const Table& old = *current;
            const std::size_t capacity = std::bit_ceil(std::max<std::size_t>(InitialCapacity, (count + 1) * 4));
            Table& grown = Publish(capacity, false);
            for (std::size_t i = 0; i <= old.Mask; i++)
            {
                const T* value = old.Slots[i].load(std::memory_order_relaxed);
                if (value != nullptr && value != GetErased())
                {
                    Place(grown, value);
                }
            }
            table.store(&grown, std::memory_order_release);
        }

        /// Makes an empty table the one writers fill.
        ///
        /// @param capacity Its slot count, a power of two.
        /// @param visible Whether readers move to it at once, or only once it is filled.
        /// @return The table made.
        Table& Publish(std::size_t capacity, bool visible = true)
        {
            auto made = std::make_unique<Table>(Table{ capacity - 1, std::make_unique<std::atomic<const T*>[]>(capacity) });
            Table& result = *made;
            tables.push_back(std::move(made));
            current = &result;
            used = 0;
            if (visible)
            {
                table.store(&result, std::memory_order_release);
            }
            return result;
        }

        std::atomic<const Table*> table = nullptr; ///< The table readers probe.
        std::mutex mutex;                          ///< Serializes writers.
        Table* current = nullptr;                  ///< The table writers fill.
        std::size_t count = 0;                     ///< The values in the map.
        std::size_t used = 0;                      ///< current's slots holding a value or the erased marker.
        /// Every table made, the current one last.
        std::vector<std::unique_ptr<Table>> tables;
    };
}
