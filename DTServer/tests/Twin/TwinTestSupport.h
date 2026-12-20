#pragma once

// Test support of the twin service tests: an in-process HubBackend (the broker of the Rust integration tests, at the hub
// level), a scripted TwinBackend (the Rust `FakeBackend`), and small helpers.
//
// FakeHubBackend follows the contract documented in Hub/Hub.h and models the real broker: subscribe() registers
// synchronously on the calling thread; publish() (Origin::Server) validates synchronously, takes ReceivedAtMs on the
// calling thread and POSTS the delivery to one FIFO worker thread (the "io_context thread"). A client's PUBLISH
// (publishFromClient) is stamped and delivered INLINE under the lock the worker's delivery also takes, so it can overtake
// posted server messages, like a message the broker's io thread accepts between a post and its delivery.
// pauseDelivery()/resumeDelivery() hold the server messages back. flush() is a barrier through the same FIFO. Delivery
// matches the filters at DELIVERY time, offers to bounded channels (drops are counted) and never offers Origin::Server
// messages to subscribeClients() subscriptions. close() is BrokerHub::close: subscribers are ended first and posted but
// undelivered server messages are dropped.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "Hub/Hub.h"
#include "Payload/TwinPayloads.h"
#include "Payload/Values.h"
#include "Twin/TwinBackend.h"
#include "Twin/TwinService.h"

namespace TwinTest
{
    using namespace DIGITAL_TWIN_SERVER;
    using std::chrono::milliseconds;

    /** The limit for everything that must happen; only reached when a test fails. */
    inline constexpr milliseconds FailureBound{30000};

    // -----------------------------------------------------------------------------------------------------------------
    // Waiting

    template <typename Predicate> void waitUntil(const std::string &What, Predicate Condition)
    {
        const auto Limit = std::chrono::steady_clock::now() + FailureBound;
        while (!Condition())
        {
            if (std::chrono::steady_clock::now() > Limit)
                throw std::runtime_error("timed out waiting for: " + What);
            std::this_thread::sleep_for(milliseconds(2));
        }
    }

    /** Lets the millisecond clock advance: afterwards nowUnixMs() is greater than it was before. */
    inline void advanceClock()
    {
        const std::int64_t Before = nowUnixMs();
        while (nowUnixMs() <= Before)
            std::this_thread::yield();
    }

    /** Opens once; a thread that waits on it continues. A latch that is open passes everybody at once. */
    class Latch
    {
    public:
        void open()
        {
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                Opened = true;
            }
            Condition.notify_all();
        }
        bool wait(milliseconds Timeout = FailureBound) const
        {
            std::unique_lock<std::mutex> Lock(Mutex);
            return Condition.wait_for(Lock, Timeout, [&] { return Opened; });
        }

    private:
        mutable std::mutex Mutex;
        mutable std::condition_variable Condition;
        bool Opened = false;
    };
    using LatchPtr = std::shared_ptr<Latch>;

    inline LatchPtr makeLatch()
    {
        return std::make_shared<Latch>();
    }

    // -----------------------------------------------------------------------------------------------------------------
    // The hub

    inline std::vector<std::string_view> splitTopic(std::string_view Text)
    {
        std::vector<std::string_view> Levels;
        std::size_t Begin = 0;
        for (;;)
        {
            const std::size_t Slash = Text.find('/', Begin);
            if (Slash == std::string_view::npos)
            {
                Levels.push_back(Text.substr(Begin));
                return Levels;
            }
            Levels.push_back(Text.substr(Begin, Slash - Begin));
            Begin = Slash + 1;
        }
    }

    inline bool topicMatches(std::string_view Filter, std::string_view Topic)
    {
        const auto F = splitTopic(Filter);
        const auto T = splitTopic(Topic);
        for (std::size_t I = 0; I < F.size(); ++I)
        {
            if (F[I] == "#")
                return true;
            if (I >= T.size())
                return false;
            if (F[I] != "+" && F[I] != T[I])
                return false;
        }
        return F.size() == T.size();
    }

    inline bool validFilter(std::string_view Filter)
    {
        if (Filter.empty() || Filter.find('\0') != std::string_view::npos)
            return false;
        const auto Levels = splitTopic(Filter);
        for (std::size_t I = 0; I < Levels.size(); ++I)
        {
            const std::string_view Level = Levels[I];
            if (Level.find('#') != std::string_view::npos && (Level != "#" || I + 1 != Levels.size()))
                return false;
            if (Level.find('+') != std::string_view::npos && Level != "+")
                return false;
        }
        return true;
    }

    class FakeHubBackend final : public HubBackend
    {
    public:
        FakeHubBackend() : Worker([this] { deliveryLoop(); }) {}
        ~FakeHubBackend() override { close(); }

        SubscribeResult subscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly) override
        {
            if (Capacity == 0)
                return {std::nullopt, HubError::ZeroCapacity};
            if (!validFilter(Filter))
                return {std::nullopt, HubError::InvalidFilter};
            auto Channel = std::make_shared<HubChannel>(Capacity);
            std::lock_guard<std::mutex> Lock(SubMutex);
            // checked under the lock: close() sets the flag and clears the list under it
            if (Closed.load())
                return {std::nullopt, HubError::Closed};
            Subs.push_back({std::string(Filter), Channel, ClientsOnly});
            return {HubSubscription(Channel), std::nullopt};
        }

        /** Hub::publish: Origin::Server, posted to the delivery thread. */
        std::optional<HubError> publish(std::string_view Topic, Bytes Payload) override
        {
            if (Topic.empty() || Topic.find_first_of(std::string_view("+#\0", 3)) != std::string_view::npos)
                return HubError::InvalidTopic;
            if (Closed.load())
                return HubError::Closed;
            Message Content{Origin::Server, makeTopic(Topic), std::move(Payload), nowUnixMs()};
            std::lock_guard<std::mutex> Lock(QueueMutex);
            if (Closed.load())
                return HubError::Closed;
            Pending.push_back({0, std::move(Content)});
            QueueCondition.notify_all();
            return std::nullopt;
        }

        /**
         * A client's PUBLISH accepted by the broker: like the broker's io thread it stamps the message and delivers it
         * INLINE (under the lock the delivery of server messages takes too), bypassing the queue of posted server
         * messages. `StampMs` overrides the arrival time.
         */
        std::optional<HubError> publishFromClient(std::string_view Topic, Bytes Payload,
                                                  std::optional<std::int64_t> StampMs = std::nullopt)
        {
            if (Topic.empty() || Topic.find_first_of(std::string_view("+#\0", 3)) != std::string_view::npos)
                return HubError::InvalidTopic;
            std::lock_guard<std::mutex> Lock(SubMutex);
            if (Closed.load())
                return HubError::Closed;
            deliverLocked(Message{Origin::Client, makeTopic(Topic), std::move(Payload), StampMs.value_or(nowUnixMs())});
            return std::nullopt;
        }

        std::uint64_t droppedTotal() const override { return Dropped.load(); }

        /** Barrier: everything posted before is delivered when this returns true. */
        bool flush(std::chrono::milliseconds Timeout) override
        {
            if (std::this_thread::get_id() == Worker.get_id() || Closed.load())
                return false;
            std::uint64_t Ticket;
            {
                std::lock_guard<std::mutex> Lock(QueueMutex);
                if (Closed.load())
                    return false;
                Ticket = ++LastTicket;
                Pending.push_back({Ticket, Message{}});
                QueueCondition.notify_all();
            }
            std::unique_lock<std::mutex> Lock(FlushMutex);
            FlushCondition.wait_for(Lock, Timeout, [&] { return DoneTicket >= Ticket || Closed.load(); });
            return DoneTicket >= Ticket;
        }

        /** Test hook: server messages stay queued (not delivered) until resumeDelivery(). Client messages still pass. */
        void pauseDelivery()
        {
            std::lock_guard<std::mutex> Lock(QueueMutex);
            Paused = true;
        }
        void resumeDelivery()
        {
            {
                std::lock_guard<std::mutex> Lock(QueueMutex);
                Paused = false;
            }
            QueueCondition.notify_all();
        }
        /** Number of server messages that were posted and not delivered yet. */
        std::size_t undeliveredServerMessages() const
        {
            std::lock_guard<std::mutex> Lock(QueueMutex);
            std::size_t Count = 0;
            for (const Item &Entry : Pending)
                Count += Entry.Ticket == 0 ? 1 : 0;
            return Count;
        }

        /**
         * Like BrokerHub::close: refuses later publishes and subscribes, ends every subscription's stream (receivers read
         * what is queued in their channel, then see Closed) and DROPS the server messages that were posted and not
         * delivered yet. Idempotent.
         */
        void close()
        {
            if (!Closed.exchange(true))
            {
                {
                    std::lock_guard<std::mutex> Lock(SubMutex);
                    for (Sub &Entry : Subs)
                        Entry.Channel->closeProducer();
                    Subs.clear();
                }
                {
                    std::lock_guard<std::mutex> Lock(QueueMutex);
                    Pending.clear();
                    Stop = true;
                }
                QueueCondition.notify_all();
                {
                    std::lock_guard<std::mutex> Lock(FlushMutex);
                }
                FlushCondition.notify_all();
            }
            if (Worker.joinable() && std::this_thread::get_id() != Worker.get_id())
                Worker.join();
        }

        /** The filters of the live subscriptions. */
        std::vector<std::string> filters() const
        {
            std::lock_guard<std::mutex> Lock(SubMutex);
            std::vector<std::string> Result;
            for (const Sub &Entry : Subs)
                if (!Entry.Channel->consumerClosed())
                    Result.push_back(Entry.Filter);
            return Result;
        }

    private:
        struct Sub
        {
            std::string Filter;
            std::shared_ptr<HubChannel> Channel;
            bool ClientsOnly;
        };
        struct Item
        {
            /** 0: a server message; otherwise the ticket of a flush() marker. */
            std::uint64_t Ticket;
            Message Content;
        };

        /** Offers to the matching subscribers; SubMutex is held. */
        void deliverLocked(const Message &Content)
        {
            for (Sub &Entry : Subs)
            {
                if (Entry.ClientsOnly && Content.MessageOrigin == Origin::Server)
                    continue;
                if (!topicMatches(Entry.Filter, Content.topicView()))
                    continue;
                if (Entry.Channel->offer(Content) == HubChannel::OfferResult::Dropped)
                    ++Dropped;
            }
            std::erase_if(Subs, [](const Sub &Entry) { return Entry.Channel->consumerClosed(); });
        }

        void deliveryLoop()
        {
            for (;;)
            {
                Item Next;
                {
                    std::unique_lock<std::mutex> Lock(QueueMutex);
                    QueueCondition.wait(Lock, [&] { return Stop || (!Paused && !Pending.empty()); });
                    if (Stop)
                        return;
                    Next = std::move(Pending.front());
                    Pending.pop_front();
                }
                if (Next.Ticket != 0)
                {
                    {
                        std::lock_guard<std::mutex> Lock(FlushMutex);
                        DoneTicket = Next.Ticket;
                    }
                    FlushCondition.notify_all();
                    continue;
                }
                std::lock_guard<std::mutex> Lock(SubMutex);
                if (!Closed.load())
                    deliverLocked(Next.Content);
            }
        }

        std::atomic<bool> Closed{false};
        std::atomic<std::uint64_t> Dropped{0};
        mutable std::mutex SubMutex;
        std::vector<Sub> Subs;
        mutable std::mutex QueueMutex;
        std::condition_variable QueueCondition;
        std::deque<Item> Pending;
        bool Paused = false;
        bool Stop = false;
        std::uint64_t LastTicket = 0;
        std::mutex FlushMutex;
        std::condition_variable FlushCondition;
        std::uint64_t DoneTicket = 0;
        std::thread Worker;
    };

    /** The broker of a test: the hub plus the "clients" that publish into it. */
    class FakeBroker
    {
    public:
        FakeBroker() : Backend(std::make_shared<FakeHubBackend>()) {}
        Hub hub() const { return Hub(Backend); }
        void close() { Backend->close(); }
        FakeHubBackend &backend() { return *Backend; }

    private:
        std::shared_ptr<FakeHubBackend> Backend;
    };

    /** An MQTT client that publishes (the `common::Client` of the Rust tests). */
    class Client
    {
    public:
        explicit Client(FakeBroker &Broker) : Broker(Broker) {}
        void publish(const std::string &Topic, const std::string &Payload) const
        {
            if (auto Error = Broker.backend().publishFromClient(Topic, Bytes(std::string_view(Payload))))
                throw std::runtime_error(std::string("client publish failed: ") + hubErrorMessage(*Error));
        }
        void publishBytes(const std::string &Topic, std::vector<std::uint8_t> Payload) const
        {
            if (auto Error = Broker.backend().publishFromClient(Topic, Bytes(std::move(Payload))))
                throw std::runtime_error(std::string("client publish failed: ") + hubErrorMessage(*Error));
        }
        void publishAt(const std::string &Topic, const std::string &Payload, std::int64_t StampMs) const
        {
            if (auto Error = Broker.backend().publishFromClient(Topic, Bytes(std::string_view(Payload)), StampMs))
                throw std::runtime_error(std::string("client publish failed: ") + hubErrorMessage(*Error));
        }

    private:
        FakeBroker &Broker;
    };

    struct Published
    {
        std::string Topic;
        std::string Payload;
        friend bool operator==(const Published &, const Published &) = default;
        friend bool operator<(const Published &A, const Published &B)
        {
            return std::tie(A.Topic, A.Payload) < std::tie(B.Topic, B.Payload);
        }
    };

    /** An MQTT client that is subscribed (a plain hub subscription sees everything, also the clients' own writes). */
    class Watcher
    {
    public:
        Watcher(FakeBroker &Broker, const std::string &Filter, std::size_t Capacity = 4096)
        {
            SubscribeResult Result = Broker.hub().subscribe(Filter, Capacity);
            if (!Result.Subscription)
                throw std::runtime_error("watcher cannot subscribe");
            Sub = std::make_unique<HubSubscription>(std::move(*Result.Subscription));
        }

        /** The next publication; throws if none arrives within the failure bound. */
        Published next()
        {
            Message Item;
            if (Sub->recv(Item, FailureBound) != HubChannel::RecvStatus::Message)
                throw std::runtime_error("timed out waiting for a publication");
            return {std::string(Item.topicView()), std::string(Item.Payload.view())};
        }

        /** The next publication, or nullopt if none arrives within `Wait`. */
        std::optional<Published> nextWithin(milliseconds Wait)
        {
            Message Item;
            if (Sub->recv(Item, Wait) != HubChannel::RecvStatus::Message)
                return std::nullopt;
            return Published{std::string(Item.topicView()), std::string(Item.Payload.view())};
        }

        /** True if nothing arrives within `Quiet` (a negative check: it can only be bounded by time). */
        bool noPublishWithin(milliseconds Quiet)
        {
            Message Item;
            return Sub->recv(Item, Quiet) == HubChannel::RecvStatus::Timeout;
        }

    private:
        std::unique_ptr<HubSubscription> Sub;
    };

    // -----------------------------------------------------------------------------------------------------------------
    // The backend

    inline std::string uuidOf(unsigned N)
    {
        char Buffer[64];
        std::snprintf(Buffer, sizeof Buffer, "00000000-0000-0000-0000-%012x", N);
        return Buffer;
    }
    inline const std::string Project = uuidOf(0xAAAA);
    inline std::string twinId(unsigned N)
    {
        return uuidOf(N);
    }

    inline TwinElement element(const std::string &Path, const std::string &Json)
    {
        return {Path, Json};
    }

    inline std::string intPayload(int Value, const std::string &TimePoint)
    {
        return R"({"time_point":")" + TimePoint + R"(","value":)" + std::to_string(Value) + "}";
    }

    inline std::string integerNow(int Value)
    {
        return IntegerValue(Value, fromUnixMillis(nowUnixMs())).toJson();
    }

    inline const std::string FunctionPayload =
        R"({"time_point":"2026-11-19T10:00:00Z","parameters":[{"name":"p","value":1.0}]})";

    inline std::string connectRequest(const std::string &Twin)
    {
        return ConnectToTwin{Project, Twin}.toJson();
    }

    inline std::string registrationRequest()
    {
        FunctionRegistrationRequest Request;
        Request.LinkedVariableReturn = "Pump::out";
        Request.LinkedVariables = {{"a", "Pump::a"}};
        Request.QualifiedName = "Pump::add";
        return Request.toJson();
    }

    struct UpdateCall
    {
        std::string Twin;
        std::string Path;
        std::string Payload;
        std::int64_t ReceivedAtMs;
    };

    struct FakeState
    {
        int LoginCalls = 0;
        /** What the twin service logged in with, in order. */
        std::vector<Credentials> Logins;
        int LoginFailuresLeft = 0;
        std::vector<std::pair<std::string, std::string>> Loads;
        std::vector<std::pair<std::string, std::string>> Registered;
        std::vector<std::string> Released;
        std::vector<UpdateCall> Updates;
        /** Every `connectTwin` call: twin and mode. */
        std::vector<std::pair<std::string, ConnectMode>> Connects;
        /** The `Derive` argument of each `updateVariable` call. */
        std::vector<bool> DeriveFlags;
        /** Wall clock (Unix ms) at which each `updateVariable` call started. */
        std::vector<std::int64_t> UpdateCallsMs;
        /** Number of `updateVariable` calls that have returned. */
        std::size_t UpdatesFinished = 0;
        int ConfigureCalls = 0;
        int ShutdownStoreCalls = 0;
    };

    /** The scripted backend of the Rust integration tests (`FakeBackend`). Thread-safe. */
    class FakeTwinBackend final : public TwinBackend
    {
    public:
        // --- scripting (call before the service runs, or while it waits) ---

        static std::shared_ptr<FakeTwinBackend> withTwin(const std::string &Id, const std::string &Name,
                                                         const std::vector<std::string> &Elements)
        {
            auto Backend = std::make_shared<FakeTwinBackend>();
            Backend->addTwin(Id, Name, Elements);
            return Backend;
        }

        /** Every element gets the initial value `Integer 0`. */
        void addTwin(const std::string &Id, const std::string &Name, const std::vector<std::string> &Elements)
        {
            const std::string Initial = integerNow(0);
            std::vector<std::pair<std::string, std::string>> Pairs;
            for (const std::string &Path : Elements)
                Pairs.emplace_back(Path, Initial);
            addTwinWithValues(Id, Name, Pairs);
        }

        /** Elements as `(path, initial value JSON)`. */
        void addTwinWithValues(const std::string &Id, const std::string &Name,
                               const std::vector<std::pair<std::string, std::string>> &Elements)
        {
            TwinInfo Info;
            Info.Name = Name;
            for (const auto &Entry : Elements)
                Info.Elements.push_back({Entry.first, Entry.second});
            std::lock_guard<std::mutex> Lock(Mutex);
            Twins[Id] = std::move(Info);
        }

        /** The next registration returns this result. */
        void queueRegistration(BackendResult<std::vector<TwinElement>> Result)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            Registrations.push_back(std::move(Result));
        }

        /** The next `updateVariable` call returns this result (the function payloads it triggered). */
        void queueUpdateResult(BackendResult<std::vector<TwinElement>> Result)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (Result.ok())
            {
                UpdateOutcome Outcome;
                Outcome.FunctionCalls = std::move(Result).value();
                UpdateResults.push_back(BackendResult<UpdateOutcome>::ok(std::move(Outcome)));
            }
            else
                UpdateResults.push_back(BackendResult<UpdateOutcome>::fail(Result.error()));
        }

        /** The next `updateVariable` call returns this outcome (derived values and function payloads). */
        void queueOutcome(UpdateOutcome Outcome)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            UpdateResults.push_back(BackendResult<UpdateOutcome>::ok(std::move(Outcome)));
        }

        /**
         * The next `updateVariable` calls wait for these latches, in order (a null entry: no wait). This replaces the
         * delays of the Rust fake: the test decides when a call "ends".
         */
        void blockUpdates(std::vector<LatchPtr> Latches)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            for (LatchPtr &Item : Latches)
                UpdateBlocks.push_back(std::move(Item));
        }

        /** The next load of the twin waits for this latch (once). */
        void blockNextLoad(LatchPtr Latch)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            LoadGate = std::move(Latch);
        }

        /** Every commit check (Auto with a loaded model) waits for this latch (a request to the server). */
        void blockChecks(LatchPtr Latch)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            CheckGate = std::move(Latch);
        }

        /** The next `Count` logins fail (call inside configure()). */
        void failFirstLogins(int Count) { State.LoginFailuresLeft = Count; }

        template <typename F> void configure(F &&Change)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            Change(*this);
        }

        // --- what happened ---
        FakeState snapshot() const
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            return State;
        }
        std::vector<std::pair<std::string, std::string>> loads() const { return snapshot().Loads; }
        std::vector<std::pair<std::string, std::string>> registered() const { return snapshot().Registered; }
        std::vector<UpdateCall> updates() const { return snapshot().Updates; }
        std::size_t maxRunning() const { return MaxRunning.load(); }

        // --- the data the tests set (under `configure`, or through the helpers above) ---
        std::map<std::string, TwinInfo> Twins;
        std::set<std::string> Failing;
        /** The next load of these twins is refused as unauthorized (expired session). */
        std::set<std::string> UnauthorizedOnce;
        /** Every load of these twins is refused as unauthorized (a rejected application key). */
        std::set<std::string> UnauthorizedAlways;
        /** The current values `connectTwin` returns for a twin that is loaded; the initial elements if not set. */
        std::map<std::string, std::vector<TwinElement>> Current;
        /** The next checked `connectTwin` of these twins finds a new commit and loads again. */
        std::set<std::string> CommitChanged;
        /** The check of the commit of these twins fails (server not reachable): the model is kept. */
        std::set<std::string> CheckFailure;
        /** The project listing works but has no such twin. */
        std::set<std::string> Absent;
        /** After the next decision "already loaded", the model is gone (released by someone else). */
        std::set<std::string> VanishAfterDecision;
        /** The check of the commit of these twins is refused with HTTP 401, every time. */
        std::set<std::string> CheckUnauthorized;
        /** Every load takes this long (simulated work). */
        milliseconds LoadDelay{0};
        /** If > 1, a load waits (at most 1 s) until that many loads run at the same time. */
        std::size_t LoadOverlap = 0;
        StoreStats Stats;
        BackendStatus ConfigureResult = backendOk();
        BackendStatus ShutdownStoreResult = backendOk();

        // --- TwinBackend ---
        BackendStatus login(const std::string &, std::uint16_t, const Credentials &Login) override
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            ++State.LoginCalls;
            State.Logins.push_back(Login);
            if (State.LoginFailuresLeft > 0)
            {
                --State.LoginFailuresLeft;
                return BackendStatus::fail({BackendError::Kind::Failed, "login refused"});
            }
            return backendOk();
        }

        BackendResult<TwinInfo> loadTwin(const Uuid &ProjectId, const Uuid &TwinId) override
        {
            LatchPtr Gate;
            milliseconds Delay;
            std::size_t Overlap;
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                State.Loads.emplace_back(ProjectId, TwinId);
                Gate = std::move(LoadGate); // taken out so that nobody holds the lock while waiting
                LoadGate = nullptr;
                Delay = LoadDelay;
                Overlap = LoadOverlap;
            }
            const std::size_t Now = Running.fetch_add(1) + 1;
            for (std::size_t Seen = MaxRunning.load(); Now > Seen && !MaxRunning.compare_exchange_weak(Seen, Now);)
            {
            }
            if (Gate)
                Gate->wait(milliseconds(10000));
            if (Overlap > 1)
            {
                const auto Limit = std::chrono::steady_clock::now() + milliseconds(1000);
                while (Running.load() < Overlap && std::chrono::steady_clock::now() < Limit)
                    std::this_thread::yield();
            }
            if (Delay.count() > 0)
                std::this_thread::sleep_for(Delay);
            BackendResult<TwinInfo> Result = [&]() -> BackendResult<TwinInfo> {
                std::lock_guard<std::mutex> Lock(Mutex);
                if (UnauthorizedOnce.erase(TwinId) > 0)
                    return BackendResult<TwinInfo>::fail({BackendError::Kind::Unauthorized, "HTTP 401"});
                if (UnauthorizedAlways.contains(TwinId))
                    return BackendResult<TwinInfo>::fail({BackendError::Kind::Unauthorized, "HTTP 401"});
                if (Failing.contains(TwinId))
                    return BackendResult<TwinInfo>::fail({BackendError::Kind::Failed, "HTTP 500"});
                if (const auto Found = Twins.find(TwinId); Found != Twins.end())
                    return BackendResult<TwinInfo>::ok(Found->second);
                return BackendResult<TwinInfo>::fail({BackendError::Kind::Failed, "unknown twin"});
            }();
            Running.fetch_sub(1);
            return Result;
        }

        BackendResult<TwinConnection> connectTwin(const Uuid &ProjectId, const Uuid &TwinId, ConnectMode Mode) override
        {
            bool IsLoaded;
            LatchPtr Check;
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                State.Connects.emplace_back(TwinId, Mode);
                IsLoaded = LoadedSet.contains(TwinId);
                Check = CheckGate;
            }
            if (Mode == ConnectMode::Republish)
            {
                // no request to the server, never loads
                if (!IsLoaded)
                {
                    TwinConnection Connection;
                    Connection.Outcome.OutcomeKind = ConnectOutcome::Kind::NotLoaded;
                    return BackendResult<TwinConnection>::ok(std::move(Connection));
                }
                return currentState(TwinId, ConnectOutcome::Kind::Republished, {});
            }
            if (Mode == ConnectMode::Auto && IsLoaded)
            {
                // the check of the commit is a request to the server
                if (Check)
                    Check->wait();
                std::lock_guard<std::mutex> Lock(Mutex);
                if (Absent.contains(TwinId))
                    return BackendResult<TwinConnection>::fail({BackendError::Kind::NotFound, "no such twin"});
                std::optional<std::pair<ConnectOutcome::Kind, std::string>> Outcome;
                if (CheckUnauthorized.contains(TwinId))
                    return BackendResult<TwinConnection>::fail({BackendError::Kind::Unauthorized, "HTTP 401"});
                if (CheckFailure.contains(TwinId))
                    Outcome.emplace(ConnectOutcome::Kind::RepublishedUnchecked, std::string("unreachable"));
                else if (CommitChanged.erase(TwinId) > 0)
                    Outcome.reset();
                else
                    Outcome.emplace(ConnectOutcome::Kind::Republished, std::string());
                if (Outcome)
                {
                    // the model is released by someone else right after the decision
                    if (VanishAfterDecision.erase(TwinId) > 0)
                        LoadedSet.erase(TwinId);
                    return currentStateLocked(TwinId, Outcome->first, Outcome->second);
                }
            }
            BackendResult<TwinInfo> Info = loadTwin(ProjectId, TwinId);
            if (!Info.ok())
                return BackendResult<TwinConnection>::fail(Info.error());
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                LoadedSet.insert(TwinId);
            }
            TwinConnection Connection;
            Connection.Info = std::move(Info).value();
            Connection.Outcome.OutcomeKind = ConnectOutcome::Kind::Loaded;
            return BackendResult<TwinConnection>::ok(std::move(Connection));
        }

        BackendResult<std::vector<TwinElement>> registerFunction(const Uuid &TwinId, const std::string &RequestJson) override
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            State.Registered.emplace_back(TwinId, RequestJson);
            if (Registrations.empty())
                return BackendResult<std::vector<TwinElement>>::ok({});
            BackendResult<std::vector<TwinElement>> Result = std::move(Registrations.front());
            Registrations.pop_front();
            return Result;
        }

        BackendStatus releaseTwin(const Uuid &TwinId) override
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            State.Released.push_back(TwinId);
            return backendOk();
        }

        BackendResult<UpdateOutcome> updateVariable(const Uuid &TwinId, const std::string &Path,
                                                    const std::string &PayloadJson, std::int64_t ReceivedAtMs,
                                                    bool Derive) override
        {
            LatchPtr Block;
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                State.DeriveFlags.push_back(Derive);
                State.UpdateCallsMs.push_back(nowUnixMs());
                State.Updates.push_back({TwinId, Path, PayloadJson, ReceivedAtMs});
                if (!UpdateBlocks.empty())
                {
                    Block = std::move(UpdateBlocks.front());
                    UpdateBlocks.pop_front();
                }
            }
            if (Block)
                Block->wait();
            std::lock_guard<std::mutex> Lock(Mutex);
            ++State.UpdatesFinished;
            if (UpdateResults.empty())
                return BackendResult<UpdateOutcome>::ok({});
            BackendResult<UpdateOutcome> Result = std::move(UpdateResults.front());
            UpdateResults.pop_front();
            return Result;
        }

        BackendStatus configureStore(const StoreSettings &) override
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            ++State.ConfigureCalls;
            return ConfigureResult;
        }

        StoreStats storeStats() override
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            return Stats;
        }

        BackendStatus shutdownStore(std::chrono::milliseconds) override
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            ++State.ShutdownStoreCalls;
            return ShutdownStoreResult;
        }

    private:
        /** The twin as `connectTwin` answers for a loaded one: its current values. */
        BackendResult<TwinConnection> currentState(const std::string &TwinId, ConnectOutcome::Kind Kind, const std::string &Reason)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            return currentStateLocked(TwinId, Kind, Reason);
        }
        BackendResult<TwinConnection> currentStateLocked(const std::string &TwinId, ConnectOutcome::Kind Kind,
                                                         const std::string &Reason)
        {
            TwinConnection Connection;
            Connection.Info = Twins.at(TwinId);
            if (const auto Found = Current.find(TwinId); Found != Current.end())
                Connection.Info.Elements = Found->second;
            Connection.Outcome.OutcomeKind = Kind;
            Connection.Outcome.Reason = Reason;
            return BackendResult<TwinConnection>::ok(std::move(Connection));
        }

        mutable std::mutex Mutex;
        FakeState State;
        LatchPtr LoadGate;
        LatchPtr CheckGate;
        std::set<std::string> LoadedSet;
        std::deque<BackendResult<std::vector<TwinElement>>> Registrations;
        std::deque<BackendResult<UpdateOutcome>> UpdateResults;
        std::deque<LatchPtr> UpdateBlocks;
        std::atomic<std::size_t> Running{0};
        std::atomic<std::size_t> MaxRunning{0};
    };

    // -----------------------------------------------------------------------------------------------------------------
    // The fixture

    inline std::uint64_t get(const std::atomic<std::uint64_t> &Counter)
    {
        return Counter.load();
    }

    inline TwinOptions defaultOptions()
    {
        TwinOptions Options;
        Options.SysmlUrl = "localhost";
        Options.SysmlPort = 8080;
        Options.Login = Credentials::password("user", "secret");
        return Options;
    }

    /** The broker and the twin service of a test. Declare watchers and clients AFTER it. */
    struct Fixture
    {
        FakeBroker Broker;
        std::unique_ptr<TwinService> Service;

        Fixture(std::shared_ptr<TwinBackend> Backend, TwinOptions Options = defaultOptions())
        {
            TwinStartResult Started = TwinService::start(Broker.hub(), std::move(Backend), std::move(Options));
            if (!Started)
                throw std::runtime_error("the twin service did not start");
            Service = std::move(Started.Service);
        }

        const TwinStats &stats() const { return Service->stats(); }

        /** `broker.shutdown()` and `service.shutdown()`. */
        void shutdown()
        {
            Broker.close();
            if (Service)
                Service->stop();
        }

        ~Fixture() { shutdown(); }
    };

    inline TwinOptions withReload()
    {
        TwinOptions Options = defaultOptions();
        Options.ReloadOnConnect = true;
        return Options;
    }

    /** Publishes a `connectToTwin` once no request is pending (so that it is not skipped as a repeat). */
    inline void requestTwin(Fixture &F, const Client &Requester, const std::string &Twin)
    {
        waitUntil("no request pending", [&] { return F.Service->pendingDownloads() == 0; });
        Requester.publish("connectToTwin", connectRequest(Twin));
    }

    /** Loads twin 1 (`Pump`, one element) and waits until the interface is published (and the clock has moved on). */
    struct LoadedPump
    {
        Fixture F;
        Watcher W;
        Client Requester;
        Client Other;

        LoadedPump(const std::shared_ptr<FakeTwinBackend> &Backend, TwinOptions Options = defaultOptions())
            : F(Backend, std::move(Options)), W(F.Broker, "Pump/#"), Requester(F.Broker), Other(F.Broker)
        {
            Requester.publish("connectToTwin", connectRequest(twinId(1)));
            for (;;)
            {
                if (W.next().Topic == "Pump/registerFunction")
                    break;
            }
            // the interface time is taken just after that publication (Loaded counts after it); client messages
            // come later, at least a millisecond after it
            waitUntil("loaded", [&] { return get(F.stats().Loaded) == 1; });
            advanceClock();
        }
    };

    /** The topics the watcher sees until `Count` publications that are not registration requests have arrived (sorted). */
    inline std::vector<Published> nextElements(Watcher &W, std::size_t Count)
    {
        std::vector<Published> Seen;
        while (Seen.size() < Count)
        {
            Published Item = W.next();
            if (Item.Topic == "Pump/registerFunction")
                continue;
            Seen.push_back(std::move(Item));
        }
        std::sort(Seen.begin(), Seen.end());
        return Seen;
    }

    /** Waits for the next publication on `Topic`, skipping the others (the client's own writes, which the watcher sees). */
    inline std::string nextOnTopic(Watcher &W, const std::string &Topic)
    {
        for (;;)
        {
            Published Item = W.next();
            if (Item.Topic == Topic)
                return Item.Payload;
        }
    }

    /** The publications of the watcher that are not the client's own write on `Written`, until `Count` have arrived. */
    inline std::vector<Published> nextButWritten(Watcher &W, const std::string &Written, std::size_t Count)
    {
        std::vector<Published> Seen;
        while (Seen.size() < Count)
        {
            Published Item = W.next();
            if (Item.Topic != Written)
                Seen.push_back(std::move(Item));
        }
        return Seen;
    }

    /** The topics the watcher sees up to and including the next `Pump/registerFunction`. */
    inline std::vector<Published> untilRegistrationRequest(Watcher &W)
    {
        std::vector<Published> Seen;
        for (;;)
        {
            Published Item = W.next();
            const bool Done = Item.Topic == "Pump/registerFunction";
            Seen.push_back(std::move(Item));
            if (Done)
                return Seen;
        }
    }

    inline BackendError failed(const std::string &Text)
    {
        return {BackendError::Kind::Failed, Text};
    }
}
