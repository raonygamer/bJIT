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
    // Finds values by guest address without locking, for lookups on every dispatch.
    //
    // Readers take no lock. Writers serialize on the map's mutex. The map does not own its
    // values: whoever inserts one keeps it alive for as long as a reader may still hold it,
    // which for bJIT means for the life of the recompiler. Tables replaced by growth are
    // kept too, since a reader may still be probing one.
    //
    // KeyOf(value) gives a value's address. Open addressing with linear probing; erased
    // slots hold a marker, so that probes for other keys go past them.
    template <class T, guest::Address (*KeyOf)(const T&)>
    class AddressMap
    {
    public:
        AddressMap()
        {
            publish(s_InitialCapacity);
        }

        AddressMap(const AddressMap&) = delete;
        AddressMap& operator=(const AddressMap&) = delete;

        const T* find(guest::Address key) const noexcept
        {
            const Table& table = *m_Table.load(std::memory_order_acquire);
            for (std::size_t i = hashOf(key) & table.Mask;; i = (i + 1) & table.Mask)
            {
                const T* value = table.Slots[i].load(std::memory_order_acquire);
                if (value == nullptr)
                {
                    return nullptr;
                }
                if (value != erased() && KeyOf(*value) == key)
                {
                    return value;
                }
            }
        }

        // Adds value under its key, unless the key has one already, which is returned.
        const T* insert(const T& value)
        {
            std::scoped_lock lock(m_Mutex);
            if (const T* existing = find(KeyOf(value)))
            {
                return existing;
            }
            // Erased slots count as used: probes go on past them until a table is rebuilt.
            if ((m_Used + 1) * 2 > m_Current->Mask + 1)
            {
                rebuild();
            }
            place(*m_Current, &value);
            m_Count++;
            return &value;
        }

        // Puts value in place of the one its key has, which a reader may still be holding,
        // with no moment in which the key has none. Returns the value replaced, if any.
        const T* replace(const T& value)
        {
            std::scoped_lock lock(m_Mutex);
            Table& table = *m_Current;
            for (std::size_t i = hashOf(KeyOf(value)) & table.Mask;; i = (i + 1) & table.Mask)
            {
                const T* current = table.Slots[i].load(std::memory_order_relaxed);
                if (current == nullptr)
                {
                    return nullptr;
                }
                if (current != erased() && KeyOf(*current) == KeyOf(value))
                {
                    table.Slots[i].store(&value, std::memory_order_release);
                    return current;
                }
            }
        }

        // Returns the value removed, if any. A reader may still be holding it.
        const T* erase(guest::Address key)
        {
            std::scoped_lock lock(m_Mutex);
            Table& table = *m_Current;
            for (std::size_t i = hashOf(key) & table.Mask;; i = (i + 1) & table.Mask)
            {
                const T* value = table.Slots[i].load(std::memory_order_relaxed);
                if (value == nullptr)
                {
                    return nullptr;
                }
                if (value != erased() && KeyOf(*value) == key)
                {
                    table.Slots[i].store(erased(), std::memory_order_release);
                    m_Count--;
                    return value;
                }
            }
        }

    private:
        struct Table
        {
            std::size_t Mask;
            std::unique_ptr<std::atomic<const T*>[]> Slots;
        };

        static constexpr std::size_t s_InitialCapacity = 4096;

        static const T* erased() noexcept
        {
            // An address no value has: the marker is never dereferenced.
            return reinterpret_cast<const T*>(alignof(T) > 1 ? 1 : 2);
        }

        static std::size_t hashOf(guest::Address key) noexcept
        {
            // Fibonacci hashing spreads nearby addresses, which code addresses are.
            return static_cast<std::size_t>((static_cast<std::uint64_t>(key) * 0x9E3779B97F4A7C15ull) >> 32);
        }

        void place(Table& table, const T* value)
        {
            for (std::size_t i = hashOf(KeyOf(*value)) & table.Mask;; i = (i + 1) & table.Mask)
            {
                const T* current = table.Slots[i].load(std::memory_order_relaxed);
                if (current == nullptr)
                {
                    m_Used++;
                    table.Slots[i].store(value, std::memory_order_release);
                    return;
                }
                if (current == erased())
                {
                    table.Slots[i].store(value, std::memory_order_release);
                    return;
                }
            }
        }

        // A new table with the values of the current one and room to grow. Readers move to
        // it when it is complete.
        void rebuild()
        {
            const Table& old = *m_Current;
            const std::size_t capacity = std::bit_ceil(std::max<std::size_t>(s_InitialCapacity, (m_Count + 1) * 4));
            Table& table = publish(capacity, false);
            for (std::size_t i = 0; i <= old.Mask; i++)
            {
                const T* value = old.Slots[i].load(std::memory_order_relaxed);
                if (value != nullptr && value != erased())
                {
                    place(table, value);
                }
            }
            m_Table.store(&table, std::memory_order_release);
        }

        Table& publish(std::size_t capacity, bool visible = true)
        {
            auto table = std::make_unique<Table>(Table{ capacity - 1, std::make_unique<std::atomic<const T*>[]>(capacity) });
            Table& result = *table;
            m_Tables.push_back(std::move(table));
            m_Current = &result;
            m_Used = 0;
            if (visible)
            {
                m_Table.store(&result, std::memory_order_release);
            }
            return result;
        }

        std::atomic<const Table*> m_Table = nullptr;
        std::mutex m_Mutex;
        Table* m_Current = nullptr;
        std::size_t m_Count = 0;
        std::size_t m_Used = 0;
        // Every table made, the current one last.
        std::vector<std::unique_ptr<Table>> m_Tables;
    };
}
