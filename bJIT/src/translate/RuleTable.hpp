#pragma once

#include <bjit/translate/Rule.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <vector>

namespace bjit::translate
{
    /// The translation rules the translator asks, in the order they were added.
    ///
    /// Translations read the rules through a Reading, which keeps those it saw until it
    /// ends; removing a rule waits for the translations that may call it, so that once Remove
    /// returns, nothing calls it again and it may go, with the library it came from.
    ///
    /// @note Thread-safe.
    class RuleTable
    {
    public:
        /// A rule added, with its ID.
        struct Entry
        {
            const std::string* Name;                     ///< Name copied before publication.
            bool Enabled;                                ///< Whether a translation may ask this rule to match.
            RuleID ID;                                   ///< Removes it with Remove.
            std::shared_ptr<const translate::Rule> Rule; ///< The rule.
        };

        /// The rules, in the order they were added.
        using Rules = std::vector<Entry>;

        /// The rules as a translation sees them, while it lives.
        ///
        /// It holds off Remove until it ends.
        class Reading
        {
        public:
            /// Takes the rules as they are now.
            ///
            /// @param table The table, which must outlive the reading.
            explicit Reading(const RuleTable& table);

            /// @return The rules as they were when the reading began.
            const Rules& GetRules() const noexcept
            {
                return *rules;
            }

        private:
            std::shared_lock<std::shared_mutex> translatingLock; ///< Holds off Remove.
            std::shared_ptr<const Rules> rules;                  ///< See GetRules.
        };

        /// Adds a rule after the others, for translations that begin from then on.
        ///
        /// @param name Display name independent of the implementing module.
        /// @param rule The rule.
        /// @return Its ID, never zero.
        RuleID Add(std::string name, std::shared_ptr<const Rule> rule);

        /// @param id Rule registration.
        /// @param enabled Whether new translations may use the rule.
        /// @return Whether the rule is still registered.
        bool SetEnabled(RuleID id, bool enabled);

        /// Removes a rule, then waits for the translations that may still call it.
        ///
        /// @param id The rule's ID.
        /// @return Whether @p id was a rule.
        /// @note Must not be called from a thread holding a Reading, which it would wait for.
        bool Remove(RuleID id);

        /// @return Whether there are no rules.
        bool IsEmpty() const noexcept;

    private:
        /// Held shared by each translation, exclusively to take a rule out.
        mutable std::shared_mutex translating;
        /// Guards publishedRules and nextID.
        mutable std::mutex mutex;
        /// The rules as translations that begin now see them; replaced whole, never changed.
        std::shared_ptr<const Rules> publishedRules = std::make_shared<const Rules>();
        /// Stable names for cached code, including rules whose modules have since unloaded.
        std::set<std::string> names;
        /// The ID of the next rule added.
        std::uint64_t nextID = 1;
    };
}
