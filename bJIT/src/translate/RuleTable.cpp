#include "translate/RuleTable.hpp"

#include <algorithm>
#include <utility>

namespace bjit
{
    RuleTable::Reading::Reading(const RuleTable& table) :
        m_Lock(table.m_Translating)
    {
        const std::scoped_lock lock(table.m_Mutex);
        m_Rules = table.m_Rules;
    }

    TranslationRuleID RuleTable::add(std::shared_ptr<const TranslationRule> rule)
    {
        const std::scoped_lock lock(m_Mutex);
        const auto id = static_cast<TranslationRuleID>(m_NextID++);
        auto rules = std::make_shared<Rules>(*m_Rules);
        rules->push_back({ id, std::move(rule) });
        m_Rules = std::move(rules);
        return id;
    }

    bool RuleTable::remove(TranslationRuleID id)
    {
        std::shared_ptr<const Rules> before;
        {
            const std::scoped_lock lock(m_Mutex);
            const auto found = std::ranges::find(*m_Rules, id, &Entry::ID);
            if (found == m_Rules->end())
            {
                return false;
            }
            auto rules = std::make_shared<Rules>(*m_Rules);
            rules->erase(rules->begin() + (found - m_Rules->begin()));
            before = std::exchange(m_Rules, std::move(rules));
        }
        // Translations that began before saw it; they end before this lock is had.
        const std::unique_lock wait(m_Translating);
        return true;
    }

    bool RuleTable::empty() const noexcept
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Rules->empty();
    }
}
