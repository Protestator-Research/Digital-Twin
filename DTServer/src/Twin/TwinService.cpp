#include "Twin/TwinService.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <variant>

#include <nlohmann/json.hpp>

#include "Logging/Log.h"
#include "Logging/Text.h"
#include "Payload/TwinPayloads.h"
#include "Payload/Values.h"
#include "Twin/TwinThreads.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        /**
         * Last topic level of a variable that has a function attached (`DigitalTwinModel::RETURN_TOPIC`): the interface
         * lists such a variable as `<variable>/return`, not as `<variable>`.
         */
        constexpr std::string_view ReturnTopic = "return";

        std::string describe(const BackendError &Error)
        {
            return Error.what();
        }

        /** Runs a backend call and turns an exception into a BackendError (a call must never end the service). */
        template <typename T, typename F> BackendResult<T> callBackend(const char *What, F &&Call)
        {
            try
            {
                return Call();
            }
            catch (const std::exception &Error)
            {
                return BackendResult<T>::fail(
                    {BackendError::Kind::Failed, std::string(What) + " ended abnormally: " + Error.what()});
            }
            catch (...)
            {
                return BackendResult<T>::fail({BackendError::Kind::Failed, std::string(What) + " ended abnormally"});
            }
        }
    }

    // ------------------------------------------------------------------------------------------------------------------
    // Public helpers

    Credentials makeCredentials(const std::string &Username, const std::string &Password, const std::string &ApplicationKey)
    {
        if (ApplicationKey.empty())
            return Credentials::password(Username, Password);
        return Credentials::applicationKey(ApplicationKey);
    }

    std::optional<std::string_view> checkTwinName(std::string_view Name)
    {
        if (Name.empty())
            return "the name is empty";
        if (Name.find_first_of("+#") != std::string_view::npos)
            return "the name contains an MQTT wildcard (+ or #)";
        if (Name.find('/') != std::string_view::npos)
            return "the name contains a topic separator (/)";
        if (Name.find('\0') != std::string_view::npos)
            return "the name contains a NUL character";
        if (Name.front() == '$')
            return "the name starts with $ (reserved topics)";
        return std::nullopt;
    }

    bool validElementPath(std::string_view Path)
    {
        if (Path.empty() || Path.find_first_of(std::string_view("+#\0", 3)) != std::string_view::npos)
            return false;
        std::size_t Begin = 0;
        for (;;)
        {
            const std::size_t Slash = Path.find('/', Begin);
            const std::size_t End = Slash == std::string_view::npos ? Path.size() : Slash;
            if (End == Begin)
                return false; // empty level
            if (Slash == std::string_view::npos)
                return true;
            Begin = Slash + 1;
        }
    }

    bool isFunctionPayload(std::string_view Json)
    {
        const nlohmann::json Parsed = nlohmann::json::parse(Json.begin(), Json.end(), nullptr, false);
        return !Parsed.is_discarded() && Parsed.is_object() && Parsed.contains("parameters");
    }

    std::unordered_set<std::string> forwardablePaths(const std::vector<TwinElement> &Elements)
    {
        std::unordered_set<std::string> Result;
        for (const TwinElement &Element : Elements)
            if (!isFunctionPayload(Element.InitialJson))
                Result.insert(Element.Path);
        return Result;
    }

    DerivedTopics derivedTopics(std::vector<TwinElement> Derived, const std::unordered_set<std::string> &Paths)
    {
        DerivedTopics Result;
        Result.Topics.reserve(Derived.size());
        for (TwinElement &Element : Derived)
        {
            std::string WithReturn = Element.Path + "/" + std::string(ReturnTopic);
            if (Paths.contains(WithReturn))
                Element.Path = std::move(WithReturn);
            else if (!Paths.contains(Element.Path))
            {
                ++Result.Dropped;
                continue;
            }
            if (!validElementPath(Element.Path) || !classify(Element.InitialJson).ok())
            {
                ++Result.Dropped;
                continue;
            }
            Result.Topics.push_back(std::move(Element));
        }
        return Result;
    }

    BackendError applicationKeyRejected(std::string_view Reason)
    {
        return {BackendError::Kind::Unauthorized,
                "the SysMLv2 server rejected the application key: it is wrong, revoked or lacks the rights for this "
                "project (HTTP 401; check sysml.application_key / DT_SYSML_APPLICATION_KEY). Detail: " +
                    std::string(Reason)};
    }

    // ------------------------------------------------------------------------------------------------------------------
    // Internals

    namespace TwinDetail
    {
        using Clock = SteadyClock;

        /**
         * One gate per twin, held by every backend call a forwarder makes for it. Whoever takes the gate knows that no
         * forwarder call is still running for the twin. A mutex with a timed (and cancellable) lock. It is FAIR (first
         * come, first served, like the tokio mutex of the Rust server): a thread that asks for the gate while others wait
         * for it queues behind them, so a republication that waits for a running update is served before the updates
         * that arrive later.
         */
        class Gate
        {
        public:
            /**
             * Waits for the gate: `Timeout` negative = without limit. A set `Cancel` flag ends the wait (false). The flag
             * is polled in slices; nobody has to wake the waiter.
             */
            bool lockFor(std::chrono::milliseconds Timeout, const std::atomic<bool> *Cancel)
            {
                const bool Forever = Timeout.count() < 0;
                const auto Deadline = Clock::now() + (Forever ? std::chrono::milliseconds(0) : Timeout);
                std::unique_lock<std::mutex> Lock(Mutex);
                if (Cancel && Cancel->load())
                    return false;
                if (!Held && Queue.empty())
                {
                    Held = true;
                    return true;
                }
                const std::uint64_t Ticket = NextTicket++;
                Queue.push_back(Ticket);
                while (Held || Queue.front() != Ticket)
                {
                    const auto Now = Clock::now();
                    if ((Cancel && Cancel->load()) || (!Forever && Now >= Deadline))
                    {
                        Queue.erase(std::find(Queue.begin(), Queue.end(), Ticket));
                        Lock.unlock();
                        Condition.notify_all(); // the next in line may be the front now
                        return false;
                    }
                    auto Until = Now + std::chrono::milliseconds(20);
                    if (!Forever && Deadline < Until)
                        Until = Deadline;
                    Condition.wait_until(Lock, Until);
                }
                Queue.pop_front();
                Held = true;
                return true;
            }

            void unlock()
            {
                {
                    std::lock_guard<std::mutex> Lock(Mutex);
                    Held = false;
                }
                Condition.notify_all();
            }

            /** Number of threads waiting for the gate. */
            std::size_t waiters() const
            {
                std::lock_guard<std::mutex> Lock(Mutex);
                return Queue.size();
            }

        private:
            mutable std::mutex Mutex;
            std::condition_variable Condition;
            bool Held = false;
            std::deque<std::uint64_t> Queue;
            std::uint64_t NextTicket = 0;
        };

        /** Owns a locked gate; unlocks it when destroyed. */
        class GateGuard
        {
        public:
            GateGuard() = default;
            explicit GateGuard(std::shared_ptr<Gate> Locked) : Held(std::move(Locked)) {}
            GateGuard(GateGuard &&Other) noexcept : Held(std::move(Other.Held)) {}
            GateGuard &operator=(GateGuard &&Other) noexcept
            {
                if (this != &Other)
                {
                    unlock();
                    Held = std::move(Other.Held);
                }
                return *this;
            }
            GateGuard(const GateGuard &) = delete;
            GateGuard &operator=(const GateGuard &) = delete;
            ~GateGuard() { unlock(); }

            explicit operator bool() const { return Held != nullptr; }
            void unlock()
            {
                if (Held)
                {
                    Held->unlock();
                    Held.reset();
                }
            }

        private:
            std::shared_ptr<Gate> Held;
        };

        /** The set of paths a client may write to, shared by the two forwarders of a twin. */
        struct PathSet
        {
            std::shared_mutex Mutex;
            std::unordered_set<std::string> Paths;
        };

        struct Shared;

        /** A forwarding thread of a twin. */
        struct Forwarder
        {
            Forwarder(std::shared_ptr<Shared> Owner, Uuid Twin, HubSubscription Subscription)
                : Owner(std::move(Owner)), Twin(std::move(Twin)), Sub(std::move(Subscription))
            {
            }
            virtual ~Forwarder() = default;
            virtual void run() = 0;

            /**
             * The next message. After the service was asked to stop, the messages that are already queued are still
             * returned; false ends the forwarder (queue empty, the hub is closed, or the forwarder was aborted).
             */
            bool next(Message &Out);
            /** The forwarder is replaced (reload) or gave up at shutdown: it ends and publishes nothing more. */
            void abort()
            {
                Aborted = true;
                Sub.interrupt();
            }
            void interrupt() { Sub.interrupt(); }
            /** Replaced, aborted, or the service has fully stopped (an abandoned thread): publish and log nothing more. */
            bool gone() const;
            /** For the log line of a thread that ends with an exception. */
            virtual const char *kind() const = 0;
            /** Takes the gate of the twin; empty if the forwarder was aborted meanwhile. */
            GateGuard lockGate();

            std::shared_ptr<Shared> Owner;
            Uuid Twin;
            HubSubscription Sub;
            std::atomic<bool> Aborted{false};
            ManagedThread Thread;
        };

        /** A pool of worker threads for the downloads. Workers that do not end by their deadline are abandoned. */
        class DownloadPool
        {
        public:
            explicit DownloadPool(std::size_t Size) : Queue(std::make_shared<QueueState>())
            {
                for (std::size_t I = 0; I < std::max<std::size_t>(Size, 1); ++I)
                {
                    std::shared_ptr<QueueState> Own = Queue;
                    Workers.emplace_back([Own] { work(*Own); });
                }
            }

            /** Queues a job; false if the pool is closed (the job is dropped). */
            bool submit(std::function<void()> Job)
            {
                {
                    std::lock_guard<std::mutex> Lock(Queue->Mutex);
                    if (Queue->Closed)
                        return false;
                    Queue->Jobs.push_back(std::move(Job));
                }
                Queue->Condition.notify_one();
                return true;
            }

            /** Drops the queued jobs; the workers end after the job they run. */
            void close()
            {
                std::deque<std::function<void()>> Dropped;
                {
                    std::lock_guard<std::mutex> Lock(Queue->Mutex);
                    Queue->Closed = true;
                    Dropped.swap(Queue->Jobs);
                }
                Queue->Condition.notify_all();
                // the destructors of the dropped jobs run here, outside the lock
            }

            /** True if every worker ended by `Deadline`; the others are abandoned. */
            bool joinFor(Clock::time_point Deadline)
            {
                bool All = true;
                for (ManagedThread &Worker : Workers)
                {
                    if (!Worker.joinFor(Deadline))
                    {
                        Worker.abandon();
                        All = false;
                    }
                }
                return All;
            }

        private:
            struct QueueState
            {
                std::mutex Mutex;
                std::condition_variable Condition;
                std::deque<std::function<void()>> Jobs;
                bool Closed = false;
            };

            static void work(QueueState &State)
            {
                for (;;)
                {
                    std::function<void()> Job;
                    {
                        std::unique_lock<std::mutex> Lock(State.Mutex);
                        State.Condition.wait(Lock, [&] { return State.Closed || !State.Jobs.empty(); });
                        if (State.Closed)
                            return;
                        Job = std::move(State.Jobs.front());
                        State.Jobs.pop_front();
                    }
                    try
                    {
                        Job();
                    }
                    catch (const std::exception &Error)
                    {
                        DT_LOG_ERROR() << "a twin task failed: " << Error.what();
                    }
                    catch (...)
                    {
                        DT_LOG_ERROR() << "a twin task failed";
                    }
                    Job = nullptr;
                }
            }

            std::shared_ptr<QueueState> Queue;
            std::vector<ManagedThread> Workers;
        };

        struct Shared : std::enable_shared_from_this<Shared>
        {
            Shared(Hub HubHandle, std::shared_ptr<TwinBackend> Backend, TwinOptions Options)
                : HubHandle(std::move(HubHandle)), Backend(std::move(Backend)), Options(std::move(Options)),
                  Pool(this->Options.PoolSize)
            {
            }

            /**
             * The hub. Every use goes through hubSubscribe / hubPublish / flushPublications, which hold `HubMutex` (shared)
             * for the call; dropHub() (end of stop()) takes it exclusively and replaces the handle by a closed Hub, so a
             * thread that was abandoned and wakes up later never touches the hub (or the io_context behind it).
             */
            std::shared_mutex HubMutex;
            Hub HubHandle;
            std::shared_ptr<TwinBackend> Backend;
            const TwinOptions Options;
            TwinStats Stats;

            /** Set at the very end of stop(): what a thread that was abandoned does afterwards is dropped silently. */
            std::atomic<bool> Stopped{false};
            /** A thread was abandoned (detached) because it did not end by its deadline. */
            std::atomic<bool> Abandoned{false};
            std::atomic<bool> FlushWarned{false};

            /** true when the service is asked to stop (or the hub ended): the forwarders then work off what is queued. */
            std::atomic<bool> Stopping{false};
            std::unique_ptr<HubSubscription> ConnectSubscription;
            Event Ended;

            std::mutex InFlightMutex;
            std::unordered_set<Uuid> InFlight;
            DownloadPool Pool;

            /** `LoggedIn` is true after a successful login. The mutex serializes login attempts. */
            std::mutex LoginMutex;
            bool LoggedIn = false;

            /**
             * The forwarding threads of a twin (`<TwinName>/registerFunction` and the variable updates). They live until
             * the twin is loaded again or the service stops. `Retired` are those that were replaced by a reload and may
             * still finish a backend call.
             */
            std::mutex ForwardersMutex;
            std::unordered_map<Uuid, std::vector<std::shared_ptr<Forwarder>>> Forwarders;
            std::vector<std::shared_ptr<Forwarder>> Retired;

            std::mutex GatesMutex;
            std::unordered_map<Uuid, std::shared_ptr<Gate>> Gates;
            /** Gates replaced after a reload gave up waiting for them; only shutdown still waits for them. */
            std::vector<std::shared_ptr<Gate>> RetiredGates;

            std::mutex LoadedMutex;
            std::unordered_set<Uuid> Loaded;

            /**
             * Per twin: when the interface (initial values after a load, the current state after a republication) was last
             * published, Unix milliseconds. Set while the gate is held, read by the variable forwarder for the corrections
             * (a client value accepted before it and applied after it must be published again).
             */
            std::mutex InterfaceMutex;
            std::unordered_map<Uuid, std::shared_ptr<std::atomic<std::int64_t>>> InterfaceTimes;

            ManagedThread LoginThread;
            ManagedThread RunThread;

            // --- the hub (see HubMutex) ---
            SubscribeResult hubSubscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly);
            std::optional<HubError> hubPublish(std::string_view Topic, Bytes Payload);
            /** Hub::flush with the bounded timeout; a timeout is logged once, the caller records its time anyway. */
            void flushPublications();
            void dropHub();

            // --- the run thread ---
            void run();
            void shutdownSequence();
            void onConnectRequest(const Message &Request);

            // --- login and connect ---
            BackendStatus ensureLogin();
            BackendResult<TwinConnection> connectOnce(const ConnectToTwin &Request, ConnectMode Mode);
            BackendResult<TwinConnection> keepLoadedModel(const Uuid &Twin, const BackendError &Original);
            BackendResult<TwinConnection> connectWithRelogin(const ConnectToTwin &Request, ConnectMode Mode);

            // --- one request ---
            GateGuard acquireTwinGate(const Uuid &Twin);
            std::optional<GateGuard> tryAcquireGate(const Uuid &Twin);
            void handleRequest(const ConnectToTwin &Request);
            void finishLoad(const ConnectToTwin &Request, TwinConnection Connection);
            void republish(const ConnectToTwin &Request, const ConnectOutcome &Decision);
            void publishCurrentState(const ConnectToTwin &Request, const TwinInfo &Info, GateGuard Gate);
            void markInterfacePublished(const Uuid &Twin);
            void publishInterface(const ConnectToTwin &Request, const TwinInfo &Info);
            std::optional<std::size_t> publishElements(const Uuid &Twin, const std::string &Name,
                                                       const std::vector<TwinElement> &Elements);
            bool publishRegistrationRequest(const Uuid &Twin, const std::string &RegisterTopic);

            // --- bookkeeping ---
            bool addForwarder(const Uuid &Twin, const std::shared_ptr<Forwarder> &Item);
            std::shared_ptr<Gate> gate(const Uuid &Twin);
            void retireGate(const Uuid &Twin);
            void waitForGates(Clock::time_point Deadline);
            void retireForwarders(const Uuid &Twin);
            void releaseAll();
            std::size_t gateWaiters(const Uuid &Twin);
        };

        // --------------------------------------------------------------------------------------------------------------
        // Forwarders

        bool Forwarder::next(Message &Out)
        {
            for (;;)
            {
                if (Aborted.load())
                    return false;
                if (Owner->Stopping.load())
                {
                    std::optional<Message> Queued = Sub.tryRecv();
                    if (!Queued)
                        return false;
                    Out = std::move(*Queued);
                    return true;
                }
                switch (Sub.recv(Out, std::chrono::milliseconds(-1)))
                {
                case HubChannel::RecvStatus::Message:
                    if (Aborted.load())
                        return false;
                    return true;
                case HubChannel::RecvStatus::Closed:
                    return false;
                case HubChannel::RecvStatus::Interrupted:
                    // stop() and abort() set their flag before they interrupt; anything else would spin
                    if (!Aborted.load() && !Owner->Stopping.load())
                        return false;
                    continue;
                case HubChannel::RecvStatus::Timeout:
                    continue;
                }
            }
        }

        bool Forwarder::gone() const
        {
            return Aborted.load() || Owner->Stopped.load();
        }

        GateGuard Forwarder::lockGate()
        {
            std::shared_ptr<Gate> Current = Owner->gate(Twin);
            if (!Current->lockFor(std::chrono::milliseconds(-1), &Aborted))
                return {};
            GateGuard Guard(std::move(Current));
            if (Aborted.load())
                return {}; // aborted while it was locking: a retired forwarder never applies anything (guard unlocks)
            return Guard;
        }

        /** Forwards client payloads on `<TwinName>/registerFunction` to the backend. */
        struct RegistrationForwarder final : Forwarder
        {
            RegistrationForwarder(std::shared_ptr<Shared> Owner, Uuid Twin, std::string Topic, std::string Name,
                                  std::shared_ptr<PathSet> Paths, HubSubscription Subscription)
                : Forwarder(std::move(Owner), std::move(Twin), std::move(Subscription)), Topic(std::move(Topic)),
                  Name(std::move(Name)), Paths(std::move(Paths))
            {
            }

            const char *kind() const override { return "registration forwarder"; }

            void run() override
            {
                TwinStats &Stats = Owner->Stats;
                Message Item;
                while (next(Item))
                {
                    ++Stats.RegistrationMessages;
                    if (Item.MessageOrigin == Origin::Server)
                    {
                        ++Stats.RegistrationsIgnored;
                        continue;
                    }
                    const std::string_view Payload = Item.Payload.view();
                    const PayloadResult<FunctionRegistrationRequest> Request = FunctionRegistrationRequest::fromJson(Payload);
                    if (!Request.ok())
                    {
                        ++Stats.RegistrationsIgnored;
                        DT_LOG_WARN() << "twin=" << Twin << " topic=" << Topic << " ignoring malformed function registration ("
                                      << Request.error().message() << ")";
                        continue;
                    }
                    if (Text::isBlank(Request.value().QualifiedName))
                    {
                        ++Stats.RegistrationsIgnored;
                        DT_LOG_DEBUG() << "twin=" << Twin << " topic=" << Topic
                                       << " ignoring function registration without a name";
                        continue;
                    }
                    const std::string Json(Payload);
                    ++Stats.RegistrationsForwarded;
                    // The gate is kept until the delta is published, so that the publication of an old load cannot
                    // overtake `publishInterface` of a reload.
                    GateGuard Held = lockGate();
                    if (!Held)
                        return; // aborted
                    const BackendResult<std::vector<TwinElement>> Result = callBackend<std::vector<TwinElement>>(
                        "function registration", [&] { return Owner->Backend->registerFunction(Twin, Json); });
                    if (gone())
                        return; // replaced meanwhile: what it caused is not published (the gate is released)
                    if (!Result.ok())
                    {
                        DT_LOG_WARN() << "twin=" << Twin << " function=" << Request.value().QualifiedName
                                      << " cannot register function: " << describe(Result.error());
                        continue;
                    }
                    const std::vector<TwinElement> &Delta = Result.value();
                    DT_LOG_DEBUG() << "twin=" << Twin << " function=" << Request.value().QualifiedName
                                   << " function registered created=" << Delta.size();
                    // Forwardable before the first value is visible, so a client that reacts to it is not ignored. The
                    // lock is not held while publishing.
                    {
                        std::unordered_set<std::string> Added = forwardablePaths(Delta);
                        std::unique_lock<std::shared_mutex> Lock(Paths->Mutex);
                        Paths->Paths.insert(Added.begin(), Added.end());
                    }
                    if (!Owner->publishElements(Twin, Name, Delta))
                        return;
                    Held.unlock();
                }
            }

            std::string Topic;
            std::string Name;
            std::shared_ptr<PathSet> Paths;
        };

        /**
         * Hands client updates of the variables of a twin to the backend, with the time the hub accepted them. `Paths` is
         * shared with the registration forwarder, which adds the variables a function registration creates.
         */
        struct VariableForwarder final : Forwarder
        {
            VariableForwarder(std::shared_ptr<Shared> Owner, Uuid Twin, std::string Name, std::shared_ptr<PathSet> Paths,
                              std::shared_ptr<std::atomic<std::int64_t>> InterfaceTime, HubSubscription Subscription)
                : Forwarder(std::move(Owner), std::move(Twin), std::move(Subscription)), Name(std::move(Name)),
                  Paths(std::move(Paths)), InterfaceTime(std::move(InterfaceTime))
            {
            }

            const char *kind() const override { return "variable forwarder"; }

            void run() override
            {
                TwinStats &Stats = Owner->Stats;
                const std::string Prefix = Name + "/";
                // Per topic (relative to the twin name, as published): when this forwarder last published anything on it
                // (a derived value or a correction, see below). Belongs to this load; a reload republishes everything.
                std::unordered_map<std::string, std::int64_t> LastServerPublishMs;
                Message Item;
                while (next(Item))
                {
                    if (Item.MessageOrigin == Origin::Server)
                        continue; // the server's own publications (not offered to a client-only subscription; a guard)
                    const std::string_view Topic = Item.topicView();
                    if (!Topic.starts_with(Prefix))
                        continue;
                    const std::string Path(Topic.substr(Prefix.size()));
                    {
                        std::shared_lock<std::shared_mutex> Lock(Paths->Mutex);
                        if (!Paths->Paths.contains(Path))
                            continue; // registerFunction, function topics, ...
                    }
                    // invalid values and function payloads are not handed to the backend (a variable takes one value)
                    {
                        const PayloadResult<ValuePayload> Classified = classify(Item.Payload.view());
                        if (!Classified.ok() || Classified.value().Content.Type == Value::Kind::Function)
                            continue;
                    }
                    const std::string Json(Item.Payload.view());
                    const std::int64_t ReceivedAtMs = Item.ReceivedAtMs;
                    const bool Derive = Owner->Options.PublishDerivedValues;
                    // The gate first: the publication of the interface happens under it, so what it published is known
                    // (and nothing more is published) once the gate is held.
                    GateGuard Held = lockGate();
                    if (!Held)
                        return; // aborted
                    // The client's own message is published again (see below) only if a server publication on its topic, or
                    // the publication of the whole interface, may have reached the subscribers after it.
                    std::int64_t Latest = InterfaceTime->load();
                    if (const auto Found = LastServerPublishMs.find(Path); Found != LastServerPublishMs.end())
                        Latest = std::max(Latest, Found->second);
                    std::optional<TwinElement> Echo;
                    if (Latest >= ReceivedAtMs)
                        Echo = TwinElement{Path, Json};
                    // The gate is kept until everything of the update is published.
                    const BackendResult<UpdateOutcome> Result = callBackend<UpdateOutcome>("variable update", [&] {
                        return Owner->Backend->updateVariable(Twin, Path, Json, ReceivedAtMs, Derive);
                    });
                    if (gone())
                        return; // replaced meanwhile: what it caused is not published (the gate is released)
                    if (!Result.ok())
                    {
                        DT_LOG_WARN() << "twin=" << Twin << " cannot update variable: " << describe(Result.error());
                        continue;
                    }
                    UpdateOutcome Outcome = Result.value();
                    // Everything is published with Origin::Server (Hub::publish), which this forwarder never hands to the
                    // backend, whatever the path. No lock is held while publishing.
                    //
                    // The broker delivers a client message to the subscribers when it accepts it, but the derived values of
                    // an earlier update only after that update was processed. If this forwarder published anything (a
                    // derived value, or a correction) on this topic at or after the arrival of this message, that may have
                    // reached the subscribers after the client value: the client value is then published once more, and the
                    // publication is recorded like any other. The publication of the interface (initial values, current
                    // state) counts for every topic. So the last message on the topic is the client's value, as far as the
                    // limits in the README allow.
                    //
                    // The hub only posts a publication (the broker's io thread delivers it later), so the time of the
                    // publication is taken after Hub::flush: it is at or after the delivery, as with the synchronous
                    // publish of the Rust server. A client message that the broker stamped before that time was
                    // delivered before the server's value or is older than it. The gate is held meanwhile.
                    std::vector<std::string> Tracked; // topics (relative) published here, whose time is recorded
                    if (Echo)
                    {
                        if (!Owner->publishElements(Twin, Name, {*Echo}))
                            return;
                        Tracked.push_back(Echo->Path);
                        ++Stats.DerivedEchoes;
                    }
                    // First the variables the model changed, then the function payloads this update triggered (which carry
                    // their current values).
                    if (Derive && !Outcome.Derived.empty())
                    {
                        DerivedTopics Mapped;
                        {
                            std::shared_lock<std::shared_mutex> Lock(Paths->Mutex);
                            Mapped = derivedTopics(std::move(Outcome.Derived), Paths->Paths);
                        }
                        if (Mapped.Dropped > 0)
                        {
                            Stats.DerivedSkipped += Mapped.Dropped;
                            DT_LOG_DEBUG() << "twin=" << Twin << " skipped=" << Mapped.Dropped
                                           << " derived values that are not in the published interface or no valid value "
                                              "payload were skipped";
                        }
                        const std::optional<std::size_t> Published = Owner->publishElements(Twin, Name, Mapped.Topics);
                        if (!Published)
                            return;
                        for (const TwinElement &Topic2 : Mapped.Topics)
                            Tracked.push_back(Topic2.Path);
                        Stats.DerivedPublished += *Published;
                    }
                    if (!Tracked.empty())
                    {
                        // after the delivery: a message the clients sent before this time is not newer than it
                        Owner->flushPublications();
                        const std::int64_t Now = nowUnixMs();
                        for (const std::string &Path2 : Tracked)
                            LastServerPublishMs[Path2] = Now;
                    }
                    if (!Outcome.FunctionCalls.empty() && !Owner->publishElements(Twin, Name, Outcome.FunctionCalls))
                        return;
                    Held.unlock();
                }
            }

            std::string Name;
            std::shared_ptr<PathSet> Paths;
            std::shared_ptr<std::atomic<std::int64_t>> InterfaceTime;
        };

        // --------------------------------------------------------------------------------------------------------------
        // The hub

        SubscribeResult Shared::hubSubscribe(std::string_view Filter, std::size_t Capacity, bool ClientsOnly)
        {
            std::shared_lock<std::shared_mutex> Lock(HubMutex);
            return ClientsOnly ? HubHandle.subscribeClients(Filter, Capacity) : HubHandle.subscribe(Filter, Capacity);
        }

        std::optional<HubError> Shared::hubPublish(std::string_view Topic, Bytes Payload)
        {
            std::shared_lock<std::shared_mutex> Lock(HubMutex);
            return HubHandle.publish(Topic, std::move(Payload));
        }

        void Shared::flushPublications()
        {
            const auto Start = Clock::now();
            bool Delivered;
            {
                std::shared_lock<std::shared_mutex> Lock(HubMutex);
                Delivered = HubHandle.flush(Options.PublishFlushTimeout);
            }
            // false at once: the hub is closed (nothing is delivered any more, nothing to wait for). false after the
            // timeout: the delivery is slow; go on, the time is recorded as if it had happened.
            if (!Delivered && Clock::now() - Start >= Options.PublishFlushTimeout && !Stopped.load() &&
                !FlushWarned.exchange(true))
                DT_LOG_WARN() << "publications were not delivered within " << Options.PublishFlushTimeout.count()
                              << " ms; the order of client values and server values on a topic may be wrong (logged once)";
        }

        void Shared::dropHub()
        {
            std::unique_lock<std::shared_mutex> Lock(HubMutex);
            HubHandle = Hub();
        }

        // --------------------------------------------------------------------------------------------------------------
        // The run thread

        void Shared::run()
        {
            for (;;)
            {
                if (Stopping.load())
                    break;
                Message Request;
                const HubChannel::RecvStatus Status = ConnectSubscription->recv(Request, std::chrono::milliseconds(-1));
                if (Status == HubChannel::RecvStatus::Message)
                {
                    onConnectRequest(Request);
                    continue;
                }
                if (Status == HubChannel::RecvStatus::Timeout)
                    continue;
                break; // Closed (the hub ended) or Interrupted (stop())
            }
            Stopping = true;
            DT_LOG_DEBUG() << "twin logic is stopping, dropped=" << ConnectSubscription->dropped();
            shutdownSequence();
            Ended.set();
        }

        void Shared::shutdownSequence()
        {
            // Like Rust: pending downloads are dropped and the running download and login tasks are NOT waited for first;
            // the forwarders get the whole drain time. The tasks get what is left of it afterwards, then they are
            // abandoned (a running backend call cannot be interrupted, the thread ends with the call).
            Pool.close(); // no new jobs
            const auto Deadline = Clock::now() + Options.ForwarderDrainTimeout;

            // The forwarders are not aborted: they end by themselves when their subscription ends (the hub is closed) or
            // after the service was asked to stop, and first work off what is queued, including a backend call that is
            // running. Only a forwarder that does not end in time (a hanging backend call) is abandoned. Then nothing of
            // ours is running in the backend any more when the twins are released and the store is shut down.
            std::vector<std::shared_ptr<Forwarder>> All;
            {
                std::lock_guard<std::mutex> Lock(ForwardersMutex);
                for (auto &Entry : Forwarders)
                    for (auto &Item : Entry.second)
                        All.push_back(std::move(Item));
                Forwarders.clear();
                for (auto &Item : Retired)
                    All.push_back(std::move(Item));
                Retired.clear();
            }
            for (const auto &Item : All)
                Item->interrupt(); // Stopping is set: they drain what is queued and end
            for (const auto &Item : All)
            {
                if (!Item->Thread.joinFor(Deadline))
                {
                    DT_LOG_WARN() << "a forwarding thread did not end in time and is abandoned twin=" << Item->Twin;
                    Item->abort();
                    if (Item->Thread.abandon())
                        Abandoned = true;
                }
            }
            All.clear();
            // an abandoned forwarder can leave a backend call behind
            waitForGates(Deadline);
            if (!Pool.joinFor(Deadline))
            {
                Abandoned = true;
                DT_LOG_WARN() << "a download did not end in time and is abandoned";
            }
            if (!LoginThread.joinFor(Deadline))
            {
                DT_LOG_WARN() << "the login did not end in time and is abandoned";
                if (LoginThread.abandon())
                    Abandoned = true;
            }
            if (Stopped.load())
                return; // this thread was abandoned itself: stop() has returned
            releaseAll();
        }

        void Shared::onConnectRequest(const Message &Request)
        {
            const PayloadResult<ConnectToTwin> Parsed = ConnectToTwin::fromJson(Request.Payload.view());
            if (!Parsed.ok())
            {
                ++Stats.Malformed;
                DT_LOG_WARN() << "ignoring malformed " << ConnectToTwinTopic << " payload (" << Parsed.error().message() << ")";
                return;
            }
            const ConnectToTwin Connect = Parsed.value();
            ++Stats.Requests;
            {
                std::lock_guard<std::mutex> Lock(InFlightMutex);
                if (InFlight.contains(Connect.TwinId))
                {
                    ++Stats.Skipped;
                    DT_LOG_WARN() << "twin=" << Connect.TwinId << " download of digital twin already in progress, request skipped";
                    return;
                }
                if (InFlight.size() >= Options.MaxPending)
                {
                    ++Stats.Skipped;
                    DT_LOG_WARN() << "twin=" << Connect.TwinId << " too many digital twin downloads pending, request skipped";
                    return;
                }
                InFlight.insert(Connect.TwinId);
            }
            // Removes the twin from the in-progress set when the job ends or is dropped.
            struct InFlightGuard
            {
                InFlightGuard(std::shared_ptr<Shared> Owner, Uuid Twin) : Owner(std::move(Owner)), Twin(std::move(Twin)) {}
                InFlightGuard(const InFlightGuard &) = delete;
                InFlightGuard &operator=(const InFlightGuard &) = delete;
                std::shared_ptr<Shared> Owner;
                Uuid Twin;
                ~InFlightGuard()
                {
                    std::lock_guard<std::mutex> Lock(Owner->InFlightMutex);
                    Owner->InFlight.erase(Twin);
                }
            };
            auto Guard = std::make_shared<InFlightGuard>(shared_from_this(), Connect.TwinId);
            std::shared_ptr<Shared> Self = shared_from_this();
            Pool.submit([Self, Connect, Guard] { Self->handleRequest(Connect); });
        }

        // --------------------------------------------------------------------------------------------------------------
        // Login and connect

        /** Logs in unless that already happened. Concurrent callers wait for the same attempt. */
        BackendStatus Shared::ensureLogin()
        {
            std::lock_guard<std::mutex> Lock(LoginMutex);
            if (LoggedIn)
                return backendOk();
            BackendStatus Result = callBackend<std::monostate>(
                "login", [&] { return Backend->login(Options.SysmlUrl, Options.SysmlPort, Options.Login); });
            if (Result.ok())
                LoggedIn = true;
            return Result;
        }

        BackendResult<TwinConnection> Shared::connectOnce(const ConnectToTwin &Request, ConnectMode Mode)
        {
            return callBackend<TwinConnection>(
                "download", [&] { return Backend->connectTwin(Request.ProjectId, Request.TwinId, Mode); });
        }

        /**
         * The check of the commit (or the load) was refused for a twin that is loaded here: keep the model. The answer
         * carries no elements; the caller reads the current state with ConnectMode::Republish. `Original` is the refusal,
         * returned if there is no loaded model to keep.
         */
        BackendResult<TwinConnection> Shared::keepLoadedModel(const Uuid &Twin, const BackendError &Original)
        {
            {
                std::lock_guard<std::mutex> Lock(LoadedMutex);
                if (!Loaded.contains(Twin))
                    return BackendResult<TwinConnection>::fail(Original);
            }
            TwinConnection Connection;
            Connection.Outcome.OutcomeKind = ConnectOutcome::Kind::RepublishedUnchecked;
            Connection.Outcome.Reason = "the session was refused (" + describe(Original) + ")";
            return BackendResult<TwinConnection>::ok(std::move(Connection));
        }

        /**
         * Connects the twin (TwinBackend::connectTwin). With a password, a refused session (expired token) logs in again
         * and tries once more. With an application key there is nothing to renew: the server rejected the key itself, so
         * the error says that and nothing is retried. If the session stays refused for a twin that is loaded already, its
         * model is kept (the check of the commit is what was refused): the outcome is RepublishedUnchecked without
         * elements. No gate is held here: this makes requests to the SysML server.
         */
        BackendResult<TwinConnection> Shared::connectWithRelogin(const ConnectToTwin &Request, ConnectMode Mode)
        {
            const bool Keep = Mode == ConnectMode::Auto;
            BackendResult<TwinConnection> First = connectOnce(Request, Mode);
            if (First.ok() || First.error().ErrorKind != BackendError::Kind::Unauthorized)
                return First;
            const std::string Reason = First.error().Message;
            if (Options.Login.isApplicationKey())
            {
                const BackendError Refusal = applicationKeyRejected(Reason);
                if (Keep)
                {
                    BackendResult<TwinConnection> Kept = keepLoadedModel(Request.TwinId, Refusal);
                    if (Kept.ok())
                        return Kept;
                }
                ++Stats.KeyRejected;
                return BackendResult<TwinConnection>::fail(Refusal);
            }
            DT_LOG_WARN() << "twin=" << Request.TwinId << " the session at the backend was refused (" << Reason
                          << "), logging in again";
            ++Stats.Relogins;
            {
                std::lock_guard<std::mutex> Lock(LoginMutex);
                LoggedIn = false;
            }
            if (const BackendStatus Login = ensureLogin(); !Login.ok())
            {
                if (Keep)
                    return keepLoadedModel(Request.TwinId, Login.error());
                return BackendResult<TwinConnection>::fail(Login.error());
            }
            BackendResult<TwinConnection> Second = connectOnce(Request, Mode);
            if (!Second.ok() && Second.error().ErrorKind == BackendError::Kind::Unauthorized && Keep)
                return keepLoadedModel(Request.TwinId, Second.error());
            return Second;
        }

        // --------------------------------------------------------------------------------------------------------------
        // One request

        /**
         * Takes the gate of the twin. If a backend call that holds it does not return within the reload timeout, the gate
         * is retired and the new one is taken (nothing else uses it yet), like a reload does.
         */
        GateGuard Shared::acquireTwinGate(const Uuid &Twin)
        {
            std::shared_ptr<Gate> Current = gate(Twin);
            if (Current->lockFor(Options.ReloadGateTimeout, nullptr))
                return GateGuard(std::move(Current));
            // The call may never return. The new forwarders get a new gate, so that they do not wait for it for ever; the
            // old one is only kept for the wait at shutdown.
            retireGate(Twin);
            DT_LOG_WARN() << "twin=" << Twin << " a backend call of the previous load is still running; the request goes on";
            std::shared_ptr<Gate> Fresh = gate(Twin);
            Fresh->lockFor(std::chrono::milliseconds(-1), nullptr);
            return GateGuard(std::move(Fresh));
        }

        /**
         * Takes the gate of the twin within the reload timeout. Empty if a backend call of a forwarder holds it for
         * longer. The gate is never retired here: the forwarders stay, so they must keep using the same gate.
         */
        std::optional<GateGuard> Shared::tryAcquireGate(const Uuid &Twin)
        {
            std::shared_ptr<Gate> Current = gate(Twin);
            if (!Current->lockFor(Options.ReloadGateTimeout, nullptr))
                return std::nullopt;
            return GateGuard(std::move(Current));
        }

        void Shared::handleRequest(const ConnectToTwin &Request)
        {
            const Uuid &Twin = Request.TwinId;
            if (Stopping.load())
                return;
            const BackendStatus Login = ensureLogin();
            if (Stopped.load())
                return;
            if (!Login.ok())
            {
                ++Stats.Failed;
                DT_LOG_ERROR() << "twin=" << Twin << " cannot load digital twin: login failed: " << describe(Login.error());
                return;
            }
            const bool Reload = Options.ReloadOnConnect;
            const ConnectMode Mode = Reload ? ConnectMode::Reload : ConnectMode::Auto;
            // Step 1: decide. This may make requests to the SysML server (the check of the commit, a login) and may load
            // the twin; no gate is held, so the forwarders of a loaded twin keep applying updates meanwhile.
            bool Kept = false;
            if (!Reload)
            {
                std::lock_guard<std::mutex> Lock(LoadedMutex);
                Kept = Loaded.contains(Twin);
            }
            BackendResult<TwinConnection> Connected = connectWithRelogin(Request, Mode);
            if (Stopped.load())
                return; // abandoned thread: stop() has returned, nothing is logged or published
            ConnectOutcome Decision;
            if (Connected.ok())
            {
                const ConnectOutcome::Kind Kind = Connected.value().Outcome.OutcomeKind;
                if (Kept && (Kind == ConnectOutcome::Kind::Republished || Kind == ConnectOutcome::Kind::RepublishedUnchecked))
                    Decision = Connected.value().Outcome;
                else
                {
                    // loaded now; or loaded in the backend but not published by this service (an earlier publication
                    // failed), so there are no forwarders to keep: a normal publication
                    finishLoad(Request, std::move(Connected).value());
                    return;
                }
            }
            else if (Kept && (Connected.error().ErrorKind == BackendError::Kind::Failed ||
                              Connected.error().ErrorKind == BackendError::Kind::Unauthorized))
            {
                // the twin is loaded and its new commit could not be loaded: keep the old model
                Decision.OutcomeKind = ConnectOutcome::Kind::RepublishedUnchecked;
                Decision.Reason = "the new commit could not be loaded (" + describe(Connected.error()) + ")";
            }
            else
            {
                ++Stats.Failed;
                DT_LOG_ERROR() << "twin=" << Twin << " error while downloading digital twin: " << describe(Connected.error());
                return;
            }
            // Step 2: the model stays; publish its current state under the gate.
            republish(Request, Decision);
        }

        /** Publishes the interface of a twin that was loaded just now (or that no forwarders were started for). */
        void Shared::finishLoad(const ConnectToTwin &Request, TwinConnection Connection)
        {
            const Uuid &Twin = Request.TwinId;
            if (Connection.Info.Name.empty())
            {
                ++Stats.Failed;
                DT_LOG_ERROR() << "twin=" << Twin << " the backend returned a digital twin without a name";
                return;
            }
            publishInterface(Request, Connection.Info);
        }

        /**
         * Step 2 of a request for a twin that is loaded already: with the gate held, reads the current values with
         * ConnectMode::Republish (no request to the server) and publishes them. The gate is never held during a request to
         * the server or a load. If the model has disappeared since step 1 (replaced or released by something else), the
         * gate is let go and the twin is loaded.
         */
        void Shared::republish(const ConnectToTwin &Request, const ConnectOutcome &Decision)
        {
            const Uuid &Twin = Request.TwinId;
            std::optional<GateGuard> Held = tryAcquireGate(Twin);
            if (Stopping.load() || Stopped.load())
                return; // nothing is published once shutdown has started (the gate is released)
            if (!Held)
            {
                ++Stats.RepublishSkipped;
                DT_LOG_WARN() << "twin=" << Twin
                              << " a backend call of the twin is still running; the current state is not published this time";
                return;
            }
            BackendResult<TwinConnection> Connected = connectOnce(Request, ConnectMode::Republish);
            if (Stopped.load())
                return;
            if (Stopping.load())
                return; // shutdown started during the call: nothing is published (the gate is released)
            if (!Connected.ok())
            {
                ++Stats.Failed;
                DT_LOG_ERROR() << "twin=" << Twin << " cannot read the current state of the digital twin: "
                               << describe(Connected.error());
                return;
            }
            if (Connected.value().Outcome.OutcomeKind == ConnectOutcome::Kind::NotLoaded)
            {
                Held->unlock();
                DT_LOG_WARN() << "twin=" << Twin << " the model of the twin is gone; loading it";
                BackendResult<TwinConnection> Loaded2 = connectWithRelogin(Request, ConnectMode::Reload);
                if (Stopped.load())
                    return;
                if (Loaded2.ok())
                    finishLoad(Request, std::move(Loaded2).value());
                else
                {
                    ++Stats.Failed;
                    DT_LOG_ERROR() << "twin=" << Twin << " error while downloading digital twin: " << describe(Loaded2.error());
                }
                return;
            }
            if (Connected.value().Info.Name.empty())
            {
                ++Stats.Failed;
                DT_LOG_ERROR() << "twin=" << Twin << " the backend returned a digital twin without a name";
                return;
            }
            if (Decision.OutcomeKind == ConnectOutcome::Kind::RepublishedUnchecked)
            {
                ++Stats.RepublishedUnchecked;
                DT_LOG_WARN() << "twin=" << Twin << " cannot check whether the twin has a new commit (" << Decision.Reason
                              << "); its current state is published";
            }
            else
                ++Stats.Republished;
            publishCurrentState(Request, Connected.value().Info, std::move(*Held));
        }

        /**
         * Publishes the current state of a twin that is loaded already, on the topics of its interface, and the empty
         * registration request. The model, the forwarders, the set of forwardable paths and the history stay as they are.
         * The gate is held by the caller until this has returned.
         */
        void Shared::publishCurrentState(const ConnectToTwin &Request, const TwinInfo &Info, GateGuard Held)
        {
            const Uuid &Twin = Request.TwinId;
            const std::optional<std::size_t> Published = publishElements(Twin, Info.Name, Info.Elements);
            if (!Published)
                return;
            publishRegistrationRequest(Twin, Info.Name + "/" + std::string(RegisterFunctionTopic));
            if (*Published > 0)
                flushPublications(); // the recorded time must not be before the delivery
            markInterfacePublished(Twin);
            Held.unlock();
            DT_LOG_INFO() << "twin=" << Twin << " name=" << Info.Name << " elements=" << Info.Elements.size()
                          << " published=" << *Published << " digital twin already loaded, current state published";
        }

        /** Notes that the interface of the twin was just published (after the publication; the gate is held). */
        void Shared::markInterfacePublished(const Uuid &Twin)
        {
            std::shared_ptr<std::atomic<std::int64_t>> Time;
            {
                std::lock_guard<std::mutex> Lock(InterfaceMutex);
                if (const auto Found = InterfaceTimes.find(Twin); Found != InterfaceTimes.end())
                    Time = Found->second;
            }
            if (Time)
                Time->store(nowUnixMs());
        }

        bool Shared::publishRegistrationRequest(const Uuid &Twin, const std::string &RegisterTopic)
        {
            const std::string Json = FunctionRegistrationRequest::empty().toJson();
            if (const std::optional<HubError> Error = hubPublish(RegisterTopic, Bytes(std::string_view(Json))))
            {
                DT_LOG_WARN() << "twin=" << Twin << " topic=" << RegisterTopic
                              << " cannot publish the registration request: " << hubErrorMessage(*Error);
                return false;
            }
            return true;
        }

        /** Port of `generateMQTTInterface`, with a valid initial value. */
        void Shared::publishInterface(const ConnectToTwin &Request, const TwinInfo &Info)
        {
            const Uuid &Twin = Request.TwinId;
            if (const std::optional<std::string_view> Reason = checkTwinName(Info.Name))
            {
                ++Stats.Failed;
                DT_LOG_ERROR() << "twin=" << Twin << " name=" << Info.Name << " twin not published: " << *Reason;
                return;
            }
            if (Stopping.load())
            {
                // loaded in the backend after the service was asked to stop: nothing is published, but the twin is
                // released with the others
                std::lock_guard<std::mutex> Lock(LoadedMutex);
                Loaded.insert(Twin);
                return;
            }
            const std::string RegisterTopic = Info.Name + "/" + std::string(RegisterFunctionTopic);
            const std::size_t Capacity = std::max<std::size_t>(Options.SubscriptionCapacity, 1);

            // A reload replaces the forwarders of the twin. Stop the old ones first, so that no message is forwarded twice
            // while the new ones are subscribed, and wait for a backend call they may still have running, so that it does
            // not overlap with what follows for the twin (the first values are published, new updates are forwarded).
            retireForwarders(Twin);
            // The gate is kept until the interface is published (end of this function): a client update accepted
            // meanwhile is not handed to the backend before, so its derived values cannot be overwritten by the initial
            // values.
            GateGuard Held = acquireTwinGate(Twin);
            if (Stopping.load() || Stopped.load())
            {
                // shutdown started while this waited for the gate: nothing is published, the twin is released with the others
                std::lock_guard<std::mutex> Lock(LoadedMutex);
                Loaded.insert(Twin);
                return;
            }
            auto InterfaceTime = std::make_shared<std::atomic<std::int64_t>>(0);
            {
                std::lock_guard<std::mutex> Lock(InterfaceMutex);
                InterfaceTimes[Twin] = InterfaceTime;
            }

            // Function topics (payload with `parameters`) are outputs of the twin: a client write there must never reach
            // backend.updateVariable, so they are not forwardable paths. Decided by the shape, not by a successful
            // classify: a function whose initial payload is invalid (e.g. a NaN parameter) must not become forwardable.
            // The set belongs to this load: a reload makes a new one for the new forwarders, and a function registration
            // adds the variables it creates.
            auto Paths = std::make_shared<PathSet>();
            Paths->Paths = forwardablePaths(Info.Elements);

            // Subscribe before publishing, so a registration cannot be missed. The server's own empty request is told
            // apart by its origin (and counted; it is one message per load, so this subscription stays a plain one).
            {
                SubscribeResult Subscribed = hubSubscribe(RegisterTopic, Capacity, false);
                if (Subscribed.Subscription)
                {
                    auto Item = std::make_shared<RegistrationForwarder>(shared_from_this(), Twin, RegisterTopic, Info.Name,
                                                                        Paths, std::move(*Subscribed.Subscription));
                    addForwarder(Twin, Item);
                }
                else
                    DT_LOG_WARN() << "twin=" << Twin << " topic=" << RegisterTopic
                                  << " cannot subscribe to function registrations: " << hubErrorMessage(*Subscribed.Error);
            }

            // Client messages only: the server's own publications (many per update, with derived values) would take room
            // in the bounded channel and could push client messages out of it.
            {
                SubscribeResult Subscribed = hubSubscribe(Info.Name + "/#", Capacity, true);
                if (Subscribed.Subscription)
                {
                    auto Item = std::make_shared<VariableForwarder>(shared_from_this(), Twin, Info.Name, Paths, InterfaceTime,
                                                                    std::move(*Subscribed.Subscription));
                    addForwarder(Twin, Item);
                }
                else
                    DT_LOG_WARN() << "twin=" << Twin << " cannot subscribe to variable updates: "
                                  << hubErrorMessage(*Subscribed.Error);
            }

            {
                std::lock_guard<std::mutex> Lock(LoadedMutex);
                Loaded.insert(Twin);
            }

            const std::optional<std::size_t> Published = publishElements(Twin, Info.Name, Info.Elements);
            if (!Published)
                return;
            publishRegistrationRequest(Twin, RegisterTopic);
            if (*Published > 0)
                flushPublications(); // the recorded time must not be before the delivery
            markInterfacePublished(Twin);
            ++Stats.Loaded;
            DT_LOG_INFO() << "twin=" << Twin << " name=" << Info.Name << " elements=" << Info.Elements.size()
                          << " published=" << *Published << " digital twin loaded, MQTT interface published";
        }

        /**
         * Publishes the elements of a twin on `<name>/<path>` with their initial value (origin of the server, which the
         * variable forwarder ignores). An element whose path is no valid topic, or whose value is no valid value payload
         * (clients parse every value, so never publish something they would reject), is skipped, counted in
         * `ElementsSkipped` and logged once per call. Returns the number of published elements, or nullopt if the hub is
         * closed.
         */
        std::optional<std::size_t> Shared::publishElements(const Uuid &Twin, const std::string &Name,
                                                           const std::vector<TwinElement> &Elements)
        {
            std::size_t Published = 0;
            std::size_t Skipped = 0;
            for (const TwinElement &Element : Elements)
            {
                if (!validElementPath(Element.Path))
                {
                    ++Skipped;
                    continue;
                }
                const std::string Topic = Name + "/" + Element.Path;
                if (const PayloadResult<ValuePayload> Valid = classify(Element.InitialJson); !Valid.ok())
                {
                    ++Skipped;
                    DT_LOG_DEBUG() << "twin=" << Twin << " topic=" << Topic
                                   << " initial value from the backend is not a valid value payload: "
                                   << Valid.error().message();
                    continue;
                }
                const std::optional<HubError> Error = hubPublish(Topic, Bytes(std::string_view(Element.InitialJson)));
                if (!Error)
                    ++Published;
                else if (*Error == HubError::Closed)
                    return std::nullopt;
                else
                    DT_LOG_WARN() << "twin=" << Twin << " topic=" << Topic
                                  << " cannot publish initial value: " << hubErrorMessage(*Error);
            }
            if (Skipped > 0)
            {
                Stats.ElementsSkipped += Skipped;
                DT_LOG_WARN() << "twin=" << Twin << " skipped=" << Skipped
                              << " elements with an invalid topic path or initial value were not published";
            }
            return Published;
        }

        // --------------------------------------------------------------------------------------------------------------
        // Bookkeeping

        /** Registers and starts a forwarding thread of the twin; false (not started) if the service is stopping. */
        bool Shared::addForwarder(const Uuid &Twin, const std::shared_ptr<Forwarder> &Item)
        {
            std::lock_guard<std::mutex> Lock(ForwardersMutex);
            if (Stopping.load())
                return false;
            Forwarders[Twin].push_back(Item);
            std::shared_ptr<Forwarder> Own = Item;
            Item->Thread = ManagedThread([Own] { Own->run(); },
                                         std::string(Item->kind()) + " of twin " + Twin);
            return true;
        }

        /** The gate of the twin. */
        std::shared_ptr<Gate> Shared::gate(const Uuid &Twin)
        {
            std::lock_guard<std::mutex> Lock(GatesMutex);
            std::shared_ptr<Gate> &Slot = Gates[Twin];
            if (!Slot)
                Slot = std::make_shared<Gate>();
            return Slot;
        }

        /** Replaces the gate of the twin by a new one; the old one stays in the list that shutdown waits for. */
        void Shared::retireGate(const Uuid &Twin)
        {
            std::lock_guard<std::mutex> Lock(GatesMutex);
            if (const auto Found = Gates.find(Twin); Found != Gates.end())
            {
                RetiredGates.push_back(std::move(Found->second));
                Gates.erase(Found);
            }
        }

        /** Waits (until `Deadline`) until no forwarder call is running for any twin. */
        void Shared::waitForGates(Clock::time_point Deadline)
        {
            std::vector<std::shared_ptr<Gate>> All;
            {
                std::lock_guard<std::mutex> Lock(GatesMutex);
                for (auto &Entry : Gates)
                    All.push_back(Entry.second);
                All.insert(All.end(), RetiredGates.begin(), RetiredGates.end());
            }
            for (const auto &Item : All)
            {
                const auto Left = std::chrono::duration_cast<std::chrono::milliseconds>(Deadline - Clock::now());
                if (!Item->lockFor(std::max(Left, std::chrono::milliseconds(0)), nullptr))
                {
                    DT_LOG_WARN() << "a backend call of a forwarding thread is still running at shutdown";
                    return;
                }
                Item->unlock();
            }
        }

        /** Tells all forwarding threads of the twin to end. A call one of them has running ends first (the gate). */
        void Shared::retireForwarders(const Uuid &Twin)
        {
            std::lock_guard<std::mutex> Lock(ForwardersMutex);
            // forget the retired forwarders that have ended since
            std::erase_if(Retired, [](const std::shared_ptr<Forwarder> &Item) {
                return Item->Thread.finished() && Item->Thread.joinFor(Clock::now());
            });
            if (const auto Found = Forwarders.find(Twin); Found != Forwarders.end())
            {
                for (auto &Item : Found->second)
                {
                    Item->abort(); // sets the flag and wakes the thread; a running backend call ends first
                    Retired.push_back(std::move(Item));
                }
                Forwarders.erase(Found);
            }
        }

        std::size_t Shared::gateWaiters(const Uuid &Twin)
        {
            std::shared_ptr<Gate> Found;
            {
                std::lock_guard<std::mutex> Lock(GatesMutex);
                if (const auto Entry = Gates.find(Twin); Entry != Gates.end())
                    Found = Entry->second;
            }
            return Found ? Found->waiters() : 0;
        }

        /** Releases all loaded twins in the backend (shutdown), waiting at most ReleaseTimeout. */
        void Shared::releaseAll()
        {
            std::vector<Uuid> Twins;
            {
                std::lock_guard<std::mutex> Lock(LoadedMutex);
                Twins.assign(Loaded.begin(), Loaded.end());
                Loaded.clear();
            }
            if (Twins.empty())
                return;
            std::shared_ptr<TwinBackend> Held = Backend;
            const bool Done = runWithTimeout(Options.ReleaseTimeout, [Held, Twins] {
                for (const Uuid &Twin : Twins)
                {
                    const BackendStatus Released = callBackend<std::monostate>("release", [&] { return Held->releaseTwin(Twin); });
                    if (!Released.ok())
                        DT_LOG_WARN() << "twin=" << Twin << " cannot release digital twin: " << describe(Released.error());
                }
            }, "release thread");
            if (!Done)
                Abandoned = true;
            if (!Done)
                DT_LOG_WARN() << "releasing the digital twins took longer than " << Options.ReleaseTimeout.count() / 1000.0
                              << " seconds";
        }
    }

    // ------------------------------------------------------------------------------------------------------------------
    // TwinService

    struct TwinService::Impl
    {
        std::shared_ptr<TwinDetail::Shared> Core;
        std::unique_ptr<StoreMonitor> Monitor;
        std::mutex StopMutex;
        bool Stopped = false;
    };

    TwinService::TwinService(std::shared_ptr<Impl> State) : State(std::move(State)) {}

    TwinService::~TwinService()
    {
        stop();
    }

    TwinStartResult TwinService::start(Hub HubHandle, std::shared_ptr<TwinBackend> Backend, TwinOptions Options)
    {
        TwinStartResult Result;
        SubscribeResult Subscribed = HubHandle.subscribe(ConnectToTwinTopic, std::max<std::size_t>(Options.SubscriptionCapacity, 1));
        if (!Subscribed.Subscription)
        {
            Result.Error = Subscribed.Error.value_or(HubError::Closed);
            return Result;
        }
        auto State = std::make_shared<Impl>();
        State->Core = std::make_shared<TwinDetail::Shared>(std::move(HubHandle), std::move(Backend), std::move(Options));
        TwinDetail::Shared &Core = *State->Core;
        Core.ConnectSubscription = std::make_unique<HubSubscription>(std::move(*Subscribed.Subscription));

        // The history store lives in the backend. It is configured before the twin logic starts: a twin loaded earlier
        // would not be recorded.
        if (Core.Options.Store)
            State->Monitor = StoreMonitor::start(Core.Backend, *Core.Options.Store, Core.Options.StoreStatsInterval);

        // The login happens in the background: if it fails (or the backend is not available) the error is logged and the
        // server keeps running; it is retried before every download.
        std::shared_ptr<TwinDetail::Shared> Own = State->Core;
        Core.LoginThread = TwinDetail::ManagedThread([Own] {
            const BackendStatus Login = Own->ensureLogin();
            if (Own->Stopped.load())
                return; // abandoned: the service has stopped, nothing is logged
            if (Login.ok())
            {
                DT_LOG_INFO() << "logged in to the Structura server";
            }
            else
            {
                DT_LOG_ERROR() << "login to the Structura server failed: " << Login.error().what()
                               << "; connectToTwin requests will retry the login";
            }
        }, "login thread");
        Core.RunThread = TwinDetail::ManagedThread([Own] { Own->run(); }, "twin run thread");
        Result.Service = std::unique_ptr<TwinService>(new TwinService(std::move(State)));
        return Result;
    }

    const TwinStats &TwinService::stats() const
    {
        return State->Core->Stats;
    }

    void TwinService::stop()
    {
        if (!State)
            return;
        std::lock_guard<std::mutex> Lock(State->StopMutex);
        if (State->Stopped)
            return;
        State->Stopped = true;
        TwinDetail::Shared &Core = *State->Core;
        Core.Stopping = true;
        Core.ConnectSubscription->interrupt();
        if (!Core.RunThread.joinFor(TwinDetail::SteadyClock::now() + Core.Options.shutdownTimeout()))
        {
            DT_LOG_WARN() << "twin logic did not stop within "
                          << std::chrono::duration_cast<std::chrono::seconds>(Core.Options.shutdownTimeout()).count()
                          << " seconds";
            if (Core.RunThread.abandon())
                Core.Abandoned = true;
        }
        // the twin logic is stopped before the store, so that no update arrives at a store that is shutting down
        if (State->Monitor)
            State->Monitor->stop(Core.Options.StoreShutdownTimeout);
        // From here on a thread that was abandoned drops what it does (publishes and logs nothing, never touches the
        // hub: it is replaced by a closed one under the lock, so there is no check-then-use race).
        Core.Stopped = true;
        Core.dropHub();
    }

    bool TwinService::abandonedThreads() const
    {
        return State->Core->Abandoned.load() || (State->Monitor && State->Monitor->abandonedThreads());
    }

    std::size_t TwinService::pendingDownloads() const
    {
        std::lock_guard<std::mutex> Lock(State->Core->InFlightMutex);
        return State->Core->InFlight.size();
    }

    std::size_t TwinService::gateWaiters(const std::string &Twin) const
    {
        return State->Core->gateWaiters(Twin);
    }

    bool TwinService::waitUntilEnded(std::chrono::milliseconds Timeout) const
    {
        return State->Core->Ended.waitFor(Timeout);
    }
}
