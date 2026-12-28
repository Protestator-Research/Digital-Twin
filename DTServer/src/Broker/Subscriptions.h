#pragma once

// Subscription store: filter to sessions with a reverse index session to filters.
// Port of DTServerRust/src/broker/subscriptions.rs. The store only knows session ids, delivery is done by the caller.
// Not thread safe: the broker state lives on one io_context thread.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Broker/Protocol.h"

namespace DIGITAL_TWIN_SERVER
{
    /** Result of SubscriptionStore::addSubscription. */
    enum class AddResult
    {
        Added,
        Updated,
        QuotaExceeded
    };

    /** One subscription of a session as returned by SubscriptionStore::subscriptionsOf. */
    struct SubscriptionInfo
    {
        std::string Filter;
        /** QoS granted to the subscriber. */
        QoS Granted = QoS::AtMostOnce;
        /** MQTT 5 No Local. */
        bool NoLocal = false;

        friend bool operator==(const SubscriptionInfo &, const SubscriptionInfo &) = default;
    };

    class SubscriptionStore
    {
    public:
        /** Adds or updates a subscription with granted QoS 0. Updating an existing filter never counts against the quota. */
        AddResult add(SessionId Session, std::string_view Filter, std::size_t MaxSubscriptions);

        /** Like add() with the MQTT 5 No Local option. An update replaces the option. */
        AddResult addWithOptions(SessionId Session, std::string_view Filter, std::size_t MaxSubscriptions, bool NoLocal);

        /** Adds or updates a subscription that is granted `Granted`. An update replaces QoS and No Local. */
        AddResult addSubscription(SessionId Session, std::string_view Filter, std::size_t MaxSubscriptions, QoS Granted,
                                  bool NoLocal);

        /** Removes one subscription. Returns true if the session had it. */
        bool remove(SessionId Session, std::string_view Filter);

        /** Removes every subscription of the session. */
        void removeAll(SessionId Session);

        /** Number of distinct filters of a session. */
        std::size_t filterCount(SessionId Session) const;

        /** Total number of (session, filter) subscriptions. */
        std::size_t subscriptionCount() const;

        /** True if no subscription is stored at all. */
        bool isEmpty() const;

        /** The subscriptions of a session, in no particular order. */
        std::vector<SubscriptionInfo> subscriptionsOf(SessionId Session) const;

        /** Sessions that receive a message on `Topic`, each once. The publisher is not excluded. */
        std::vector<SessionId> matching(std::string_view Topic) const;

        /**
         * Like matching() for a message published by `Publisher` (0 = none is not used: pass nullopt via the overload
         * below): a subscription with No Local does not count for the publisher.
         */
        std::vector<SessionId> matchingFrom(std::string_view Topic, std::optional<SessionId> Publisher) const;

        /**
         * Like matchingFrom(), with the QoS each session is granted for the message: the highest QoS of its matching
         * subscriptions (that count for the publisher). One entry per session, in no particular order.
         */
        std::vector<std::pair<SessionId, QoS>> targetsFrom(std::string_view Topic, std::optional<SessionId> Publisher) const;

    private:
        struct Options
        {
            QoS Granted = QoS::AtMostOnce;
            bool NoLocal = false;
        };

        std::unordered_map<std::string, std::vector<std::pair<SessionId, Options>>> ByFilter;
        std::unordered_map<SessionId, std::unordered_set<std::string>> BySession;
    };
}
