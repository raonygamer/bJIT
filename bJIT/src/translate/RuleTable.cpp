#include "translate/RuleTable.hpp"

#include <algorithm>
#include <utility>

namespace bjit::translate
{
    RuleTable::Reading::Reading(const RuleTable& table) :
        translatingLock(table.translating)
    {
        const std::scoped_lock lock(table.mutex);
        rules = table.publishedRules;
    }

    RuleID RuleTable::Add(std::string name, std::shared_ptr<const Rule> rule)
    {
        const std::scoped_lock lock(mutex);
        const auto id = static_cast<RuleID>(nextID++);
        auto rules = std::make_shared<Rules>(*publishedRules);
        const auto label = names.insert(std::move(name)).first;
        rules->push_back({ &*label, true, id, std::move(rule) });
        publishedRules = std::move(rules);
        return id;
    }

    bool RuleTable::SetEnabled(RuleID id, bool enabled)
    {
        const std::scoped_lock lock(mutex);
        const auto found = std::ranges::find(*publishedRules, id, &Entry::ID);
        if (found == publishedRules->end())
        {
            return false;
        }
        if (found->Enabled != enabled)
        {
            auto rules = std::make_shared<Rules>(*publishedRules);
            (*rules)[static_cast<std::size_t>(found - publishedRules->begin())].Enabled = enabled;
            publishedRules = std::move(rules);
        }
        return true;
    }

    bool RuleTable::Remove(RuleID id)
    {
        std::shared_ptr<const Rules> before;
        {
            const std::scoped_lock lock(mutex);
            const auto found = std::ranges::find(*publishedRules, id, &Entry::ID);
            if (found == publishedRules->end())
            {
                return false;
            }
            auto rules = std::make_shared<Rules>(*publishedRules);
            rules->erase(rules->begin() + (found - publishedRules->begin()));
            before = std::exchange(publishedRules, std::move(rules));
        }
        // Translations that began before saw it; they end before this lock is had.
        const std::unique_lock wait(translating);
        return true;
    }

    bool RuleTable::IsEmpty() const noexcept
    {
        const std::scoped_lock lock(mutex);
        return publishedRules->empty();
    }
}
