#pragma once

#include <bjit/TranslationRule.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace bjit
{
    // The translation rules the translator asks, in the order they were added.
    //
    // Thread-safe. Translations read the rules through a Reading, which keeps those it saw
    // until it ends; removing a rule waits for the translations that may call it, so that
    // once remove returns, nothing calls it again and it may go, with the library it came
    // from.
    class RuleTable
    {
    public:
        struct Entry
        {
            TranslationRuleID ID;
            std::shared_ptr<const TranslationRule> Rule;
        };

        using Rules = std::vector<Entry>;

        // The rules as a translation sees them, while it lives.
        class Reading
        {
        public:
            explicit Reading(const RuleTable& table);

            const Rules& rules() const noexcept
            {
                return *m_Rules;
            }

        private:
            std::shared_lock<std::shared_mutex> m_Lock;
            std::shared_ptr<const Rules> m_Rules;
        };

        TranslationRuleID add(std::shared_ptr<const TranslationRule> rule);
        // Whether id was a rule; waits for the translations that may still call it.
        bool remove(TranslationRuleID id);

        bool empty() const noexcept;

    private:
        // Held shared by each translation, exclusively to take a rule out.
        mutable std::shared_mutex m_Translating;
        mutable std::mutex m_Mutex;
        std::shared_ptr<const Rules> m_Rules = std::make_shared<const Rules>();
        std::uint64_t m_NextID = 1;
    };
}
