#include "Broker/Subscriptions.h"

#include <algorithm>

#include "Broker/Topic.h"

namespace DIGITAL_TWIN_SERVER
{
    AddResult SubscriptionStore::add(SessionId Session, std::string_view Filter, std::size_t MaxSubscriptions)
    {
        return addWithOptions(Session, Filter, MaxSubscriptions, false);
    }

    AddResult SubscriptionStore::addWithOptions(SessionId Session, std::string_view Filter, std::size_t MaxSubscriptions,
                                                bool NoLocal)
    {
        return addSubscription(Session, Filter, MaxSubscriptions, QoS::AtMostOnce, NoLocal);
    }

    AddResult SubscriptionStore::addSubscription(SessionId Session, std::string_view Filter, std::size_t MaxSubscriptions,
                                                 QoS Granted, bool NoLocal)
    {
        const Options Opts{Granted, NoLocal};
        const std::string Key(Filter);
        if (const auto It = ByFilter.find(Key); It != ByFilter.end())
        {
            for (auto &Entry : It->second)
            {
                if (Entry.first == Session)
                {
                    Entry.second = Opts;
                    return AddResult::Updated;
                }
            }
        }
        auto &Owned = BySession[Session];
        if (Owned.size() >= MaxSubscriptions)
        {
            if (Owned.empty())
                BySession.erase(Session);
            return AddResult::QuotaExceeded;
        }
        Owned.insert(Key);
        ByFilter[Key].emplace_back(Session, Opts);
        return AddResult::Added;
    }

    bool SubscriptionStore::remove(SessionId Session, std::string_view Filter)
    {
        const std::string Key(Filter);
        bool Removed = false;
        if (const auto It = ByFilter.find(Key); It != ByFilter.end())
        {
            auto &Sessions = It->second;
            const auto NewEnd = std::remove_if(Sessions.begin(), Sessions.end(),
                                               [Session](const auto &E) { return E.first == Session; });
            Removed = NewEnd != Sessions.end();
            Sessions.erase(NewEnd, Sessions.end());
            if (Sessions.empty())
                ByFilter.erase(It);
        }
        if (const auto It = BySession.find(Session); It != BySession.end())
        {
            It->second.erase(Key);
            if (It->second.empty())
                BySession.erase(It);
        }
        return Removed;
    }

    void SubscriptionStore::removeAll(SessionId Session)
    {
        const auto It = BySession.find(Session);
        if (It == BySession.end())
            return;
        const auto Filters = std::move(It->second);
        BySession.erase(It);
        for (const auto &Filter : Filters)
        {
            const auto F = ByFilter.find(Filter);
            if (F == ByFilter.end())
                continue;
            auto &Sessions = F->second;
            Sessions.erase(std::remove_if(Sessions.begin(), Sessions.end(),
                                          [Session](const auto &E) { return E.first == Session; }),
                           Sessions.end());
            if (Sessions.empty())
                ByFilter.erase(F);
        }
    }

    std::size_t SubscriptionStore::filterCount(SessionId Session) const
    {
        const auto It = BySession.find(Session);
        return It == BySession.end() ? 0 : It->second.size();
    }

    std::size_t SubscriptionStore::subscriptionCount() const
    {
        std::size_t Count = 0;
        for (const auto &Entry : BySession)
            Count += Entry.second.size();
        return Count;
    }

    bool SubscriptionStore::isEmpty() const
    {
        return ByFilter.empty() && BySession.empty();
    }

    std::vector<SubscriptionInfo> SubscriptionStore::subscriptionsOf(SessionId Session) const
    {
        std::vector<SubscriptionInfo> Result;
        const auto It = BySession.find(Session);
        if (It == BySession.end())
            return Result;
        for (const auto &Filter : It->second)
        {
            const auto F = ByFilter.find(Filter);
            if (F == ByFilter.end())
                continue;
            for (const auto &Entry : F->second)
            {
                if (Entry.first == Session)
                {
                    Result.push_back({Filter, Entry.second.Granted, Entry.second.NoLocal});
                    break;
                }
            }
        }
        return Result;
    }

    std::vector<SessionId> SubscriptionStore::matching(std::string_view Topic) const
    {
        return matchingFrom(Topic, std::nullopt);
    }

    std::vector<SessionId> SubscriptionStore::matchingFrom(std::string_view Topic, std::optional<SessionId> Publisher) const
    {
        std::vector<SessionId> Result;
        for (const auto &Target : targetsFrom(Topic, Publisher))
            Result.push_back(Target.first);
        return Result;
    }

    std::vector<std::pair<SessionId, QoS>> SubscriptionStore::targetsFrom(std::string_view Topic,
                                                                          std::optional<SessionId> Publisher) const
    {
        std::unordered_map<SessionId, QoS> Best;
        for (const auto &[Filter, Sessions] : ByFilter)
        {
            if (!matchFilter(Filter, Topic))
                continue;
            for (const auto &[Session, Opts] : Sessions)
            {
                if (Publisher == Session && Opts.NoLocal)
                    continue;
                const auto [It, Inserted] = Best.emplace(Session, Opts.Granted);
                if (!Inserted && qosBits(Opts.Granted) > qosBits(It->second))
                    It->second = Opts.Granted;
            }
        }
        return {Best.begin(), Best.end()};
    }
}
