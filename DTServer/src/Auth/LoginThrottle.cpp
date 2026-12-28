#include "Auth/LoginThrottle.h"

#include <algorithm>
#include <utility>

namespace DIGITAL_TWIN_SERVER
{
    using SteadyTime = std::chrono::steady_clock::time_point;

    PendingGuard::PendingGuard(std::shared_ptr<LoginThrottle> Throttle, boost::asio::ip::address Ip, bool Counted)
        : Throttle(std::move(Throttle)), Ip(std::move(Ip)), Counted(Counted)
    {
    }

    PendingGuard::PendingGuard(PendingGuard &&Other) noexcept
        : Throttle(std::move(Other.Throttle)), Ip(std::move(Other.Ip)), Counted(std::exchange(Other.Counted, false))
    {
    }

    PendingGuard &PendingGuard::operator=(PendingGuard &&Other) noexcept
    {
        if (this != &Other)
        {
            release();
            Throttle = std::move(Other.Throttle);
            Ip = std::move(Other.Ip);
            Counted = std::exchange(Other.Counted, false);
        }
        return *this;
    }

    PendingGuard::~PendingGuard() { release(); }

    void PendingGuard::release()
    {
        if (Counted && Throttle)
            Throttle->endPending(Ip);
        Counted = false;
        Throttle.reset();
    }

    LoginThrottle::LoginThrottle(ThrottleConfig Config, ThrottleClock Clock)
        : Config(Config), Clock(std::move(Clock))
    {
        // a huge configured duration must not overflow when it is added to a time point: clamp it
        this->Config.Window = std::min(this->Config.Window, THROTTLE_MAX_DURATION);
        this->Config.Block = std::min(this->Config.Block, THROTTLE_MAX_DURATION);
    }

    std::shared_ptr<LoginThrottle> LoginThrottle::create(ThrottleConfig Config, ThrottleClock Clock)
    {
        return std::shared_ptr<LoginThrottle>(new LoginThrottle(Config, std::move(Clock)));
    }

    SteadyTime LoginThrottle::now() const { return Clock ? Clock() : std::chrono::steady_clock::now(); }

    template <typename Key>
    bool LoginThrottle::blocked(const std::map<Key, Entry> &Map, const Key &K, SteadyTime Now) const
    {
        const auto It = Map.find(K);
        return It != Map.end() && It->second.BlockedUntil && *It->second.BlockedUntil > Now;
    }

    template <typename Key> void LoginThrottle::fail(std::map<Key, Entry> &Map, const Key &K)
    {
        const SteadyTime Now = now();
        if (Map.size() >= THROTTLE_MAX_TRACKED && Map.find(K) == Map.end())
        {
            for (auto It = Map.begin(); It != Map.end();)
            {
                const bool Keep = (It->second.BlockedUntil && *It->second.BlockedUntil > Now) ||
                                  It->second.WindowStart + Config.Window > Now;
                It = Keep ? std::next(It) : Map.erase(It);
            }
            if (Map.size() >= THROTTLE_MAX_TRACKED)
            {
                const auto Oldest = std::min_element(Map.begin(), Map.end(), [](const auto &A, const auto &B)
                                                     { return A.second.WindowStart < B.second.WindowStart; });
                if (Oldest != Map.end())
                    Map.erase(Oldest);
            }
        }
        auto [It, Inserted] = Map.try_emplace(K, Entry{0, Now, std::nullopt});
        (void)Inserted;
        Entry &E = It->second;
        if (E.WindowStart + Config.Window <= Now)
        {
            E.Failures = 0;
            E.WindowStart = Now;
        }
        E.Failures += 1;
        if (E.Failures >= Config.MaxFailures)
        {
            E.BlockedUntil = Now + Config.Block;
            E.Failures = 0;
            E.WindowStart = Now;
        }
    }

    BeginResult LoginThrottle::begin(std::string_view Username, const boost::asio::ip::address &Ip)
    {
        const SteadyTime Now = now();
        std::lock_guard Lock(Mutex);
        if (Config.MaxFailures > 0)
        {
            const std::string User(Username);
            if (blocked(Ips, Ip, Now) || blocked(Users, User, Now))
                return {std::nullopt, Denied::Blocked};
        }
        const std::size_t Limit = Config.MaxPendingPerIp;
        const bool Counted = Limit > 0;
        if (Counted)
        {
            std::size_t &N = Pending[Ip];
            if (N >= Limit)
                return {std::nullopt, Denied::TooManyPending};
            ++N;
        }
        return {PendingGuard(shared_from_this(), Ip, Counted), std::nullopt};
    }

    void LoginThrottle::recordFailure(std::string_view Username, const boost::asio::ip::address &Ip)
    {
        if (Config.MaxFailures == 0)
            return;
        std::lock_guard Lock(Mutex);
        fail(Users, std::string(Username));
        fail(Ips, Ip);
    }

    void LoginThrottle::recordSuccess(std::string_view Username)
    {
        std::lock_guard Lock(Mutex);
        const auto It = Users.find(std::string(Username));
        if (It != Users.end())
            Users.erase(It);
    }

    void LoginThrottle::endPending(const boost::asio::ip::address &Ip)
    {
        std::lock_guard Lock(Mutex);
        const auto It = Pending.find(Ip);
        if (It != Pending.end() && --It->second == 0)
            Pending.erase(It);
    }
}
