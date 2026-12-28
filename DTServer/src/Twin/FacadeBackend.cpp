#include "Twin/FacadeBackend.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/uuid/string_generator.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <BECommunicationService.h>
#include <BaseFuctions/StringExtention.hpp>
#include <DigitalTwinManager.h>
#include <MQTT/entities/FunctionRegistrationRequest.hpp>
#include <MQTT/entities/values/BooleanValueEntity.h>
#include <MQTT/entities/values/ComplexValueEntity.h>
#include <MQTT/entities/values/IntegerValueEntity.h>
#include <MQTT/entities/values/PositiveValueEntity.h>
#include <MQTT/entities/values/RationalValueEntity.h>
#include <MQTT/entities/values/RealValueEntity.h>
#include <MQTT/entities/values/StringValueEntity.h>
#include <DigitalTwinStore.h>
#include <Model/DigitalTwinModel.h>
#include <Model/State/ValueCodec.h>
#include <Services/IMqttClientService.h>
#include <entities/DigitalTwin.h>
#include <sysmlv2/service/online/HttpException.h>

#include "Logging/Log.h"

namespace DigitalTwin::Server
{
    namespace
    {
        namespace History = DigitalTwin::Store;
        using Clock = std::chrono::system_clock;

        // Error codes of the facade (DTServerRust/ffi/dt_facade.h); they are mapped to BackendError at the end of each
        // public method (see makeError, the port of check() in ffi.rs).
        constexpr int CodeInvalidArgument = 1;
        constexpr int CodeNotLoggedIn = 2;
        constexpr int CodeNotFound = 3;
        constexpr int CodeBackendError = 4;
        constexpr int CodeUnknownError = 5;
        // The backend refused the session (HTTP 401): the caller logs in again and retries once.
        constexpr int CodeUnauthorized = 6;

        // The housekeeping thread looks for checkpoints that are due (new month, gap) this often.
        constexpr std::chrono::seconds HousekeepingPeriod{30};
        // A twin whose registration in the store failed is registered again on an update, at most this often.
        constexpr std::chrono::seconds RegistrationRetry{30};

        // The model library publishes through this interface only in DigitalTwinManager::generateMQTTInterface and
        // addDigitalTwinAndCreateModel, neither of which the backend calls. The manager still needs an instance.
        class NoopMqttClient : public DigitalTwin::Communication::IMqttClientService
        {
        public:
            void publish(std::string, std::string) override {}
            void subscribe(std::string, std::function<void(std::string, std::string)>) override {}
        };

        // One login. Models keep it alive through a shared_ptr, so a new login does not pull the manager away
        // from a model that is still in use.
        struct Session
        {
            std::unique_ptr<DigitalTwin::Backend::Communication::CommunicationService> Communication;
            NoopMqttClient Mqtt;
            std::unique_ptr<DigitalTwin::DigitalTwinManager> Manager;
            // The session was created with an application key (the key is in State::ApplicationKeys).
            bool UsesApplicationKey = false;
        };

        struct ModelEntry
        {
            std::shared_ptr<Session> Owner; // declared first: destroyed after the model
            std::unique_ptr<DigitalTwin::Model::DigitalTwinModel> Model;
            std::mutex ModelMutex; // the model is not thread safe

            // What the registration in the store needs: set before the entry is published, never changed.
            std::string ProjectIdText;
            std::string TwinIdText;
            std::string TwinName;
            std::string CommitIdText;
            // The commit the model was built from (always set, unlike CommitIdText); empty if it has none.
            std::string LoadedCommit;
            std::vector<DigitalTwin::Model::ModelElementInfo> Tree;

            // History state, guarded by ModelMutex.
            bool Registered = false; // the twin is known to the store (VersionNo is valid)
            int32_t VersionNo = 0;
            bool RegistrationInProgress = false;
            std::chrono::steady_clock::time_point NextRegistrationAttempt{};
            bool ChangedSinceCheckpoint = false;
            // The model was replaced (load of the same twin) or released: nothing it does is recorded any more, and
            // an update that still reaches it is refused.
            bool Retired = false;
        };

        // Lock order. There are three kinds of lock and no code path holds two of the first two at once:
        //  - State::Mutex guards the maps and the store pointer. It is held only to copy or change them; no other
        //    lock is taken while it is held.
        //  - ModelEntry::ModelMutex guards one model and its history state. It is taken without any other of these
        //    locks held (callers first copy the entry out of the map under State::Mutex, then release it). While it
        //    is held, only the store's own mutex (a leaf: it calls nothing back) may be taken, and the model mutex
        //    is released around the one blocking database call (registration).
        //  - A per-twin load mutex (State::LoadLocks) is taken by loadTwin before anything else of this
        //    list is held and kept until the model is swapped in. Under it State::Mutex, ModelMutex of the old
        //    entry and the store's mutex are taken one after the other, never the other way round: nothing that
        //    holds State::Mutex or a ModelMutex ever waits for a load mutex.
        //  - HousekeepingMutex only protects the stop flag of the housekeeping thread and is held while waiting.
        // So State::Mutex is never taken under a ModelMutex. The housekeeping thread copies the list of entries
        // under State::Mutex and then locks the models one at a time, never two.
        struct State
        {
            std::mutex Mutex;
            std::shared_ptr<Session> Current;
            // Every application key that was ever used for a session, for removing it from error messages. The
            // sessions are shared with the models (a model keeps its session alive), so a message can come from an
            // older session than the current one; a key is never removed. Guarded by KeysMutex, a leaf lock.
            std::mutex KeysMutex;
            std::vector<std::string> ApplicationKeys;
            std::map<boost::uuids::uuid, std::shared_ptr<ModelEntry>> Models;
            // One mutex per twin id that serialises the retire-register-swap section of loadTwin. Entries
            // are never removed (a few bytes per twin). Guarded by Mutex; the mutexes themselves are not.
            std::map<boost::uuids::uuid, std::shared_ptr<std::mutex>> LoadLocks;

            // History store, guarded by Mutex.
            std::shared_ptr<History::DigitalTwinStore> HistoryStore;
            bool StoreConfigured = false;
            bool StoreShutdownStarted = false;
            bool StoreShutDown = false;
            std::thread Housekeeper;

            std::mutex HousekeepingMutex;
            std::condition_variable HousekeepingWake;
            bool HousekeepingStop = false;
        };

        // Deliberately leaked: a blocking call may still run on another thread while the process exits, and
        // destroying the mutex, the sessions and the models (static destruction order, exit handlers) under it
        // would be a race. The operating system reclaims the memory.
        State &globalState()
        {
            static State &Instance = *new State;
            return Instance;
        }

        // A code and a message, the internal form of an error until it is mapped to a BackendError.
        struct Failure
        {
            int Code = CodeUnknownError;
            std::string Message;
        };

        // Replaces invalid UTF-8 by U+FFFD (one per maximal ill-formed subpart, like Rust's String::from_utf8_lossy):
        // the cxx bridge did this for every string that crossed it, and the payloads and messages are published as
        // JSON text. Never throws more than std::string itself does.
        std::string lossyUtf8(const std::string &Text)
        {
            std::string Out;
            Out.reserve(Text.size());
            const auto *Bytes = reinterpret_cast<const unsigned char *>(Text.data());
            const std::size_t Size = Text.size();
            std::size_t I = 0;
            auto replacement = [&Out]() { Out += "\xEF\xBF\xBD"; };
            while (I < Size)
            {
                const unsigned char Lead = Bytes[I];
                if (Lead < 0x80)
                {
                    Out += static_cast<char>(Lead);
                    ++I;
                    continue;
                }
                std::size_t Length = 0;
                unsigned char Low = 0x80;
                unsigned char High = 0xBF;
                if (Lead >= 0xC2 && Lead <= 0xDF)
                    Length = 2;
                else if (Lead >= 0xE0 && Lead <= 0xEF)
                {
                    Length = 3;
                    if (Lead == 0xE0)
                        Low = 0xA0;
                    if (Lead == 0xED)
                        High = 0x9F;
                }
                else if (Lead >= 0xF0 && Lead <= 0xF4)
                {
                    Length = 4;
                    if (Lead == 0xF0)
                        Low = 0x90;
                    if (Lead == 0xF4)
                        High = 0x8F;
                }
                else
                {
                    replacement();
                    ++I;
                    continue;
                }
                std::size_t Taken = 1;
                bool Valid = true;
                for (; Taken < Length; ++Taken)
                {
                    if (I + Taken >= Size)
                    {
                        Valid = false;
                        break;
                    }
                    const unsigned char Next = Bytes[I + Taken];
                    const unsigned char Min = Taken == 1 ? Low : 0x80;
                    const unsigned char Max = Taken == 1 ? High : 0xBF;
                    if (Next < Min || Next > Max)
                    {
                        Valid = false;
                        break;
                    }
                }
                if (Valid)
                {
                    Out.append(Text, I, Length);
                    I += Length;
                }
                else
                {
                    replacement();
                    I += Taken; // the maximal subpart that was well-formed so far
                }
            }
            return Out;
        }

        // Defence in depth: the text of a library exception for an HTTP status that describeBackendError does not
        // know is what() of the library, whose content is not under our control. A configured application key is
        // replaced in every message that leaves this module.
        std::string redactApplicationKeys(std::string Message)
        {
            std::vector<std::string> Keys;
            {
                std::lock_guard Lock(globalState().KeysMutex);
                Keys = globalState().ApplicationKeys;
            }
            static const std::string Replacement = "<application key>";
            for (const auto &Key : Keys)
            {
                if (Key.empty())
                    continue;
                for (std::size_t At = Message.find(Key); At != std::string::npos; At = Message.find(Key, At))
                {
                    Message.replace(At, Key.size(), Replacement);
                    At += Replacement.size();
                }
            }
            return Message;
        }

        // KeySession: the failing request was made with an application key. Then an HTTP 401 means the server
        // rejected the key, and the advice of describeBackendError ("Your session has expired ... log in again") is
        // wrong: only the detail of the server's own answer, if there is one, is kept (the caller adds the rest).
        std::string describe(const std::exception &E, bool KeySession = false)
        {
            try
            {
                if (KeySession)
                {
                    if (auto Http = dynamic_cast<const SysMLv2::API::EXCEPTIONS::HTTPException *>(&E))
                        if (Http->httpErrorCode() == 401)
                            return redactApplicationKeys(Http->serverErrorCode());
                }
                return redactApplicationKeys(DigitalTwin::Backend::Communication::CommunicationService::describeBackendError(E));
            }
            catch (...)
            {
                return "backend error";
            }
        }

        // HTTP 401 means the session expired: the caller logs in again and retries once.
        int codeFor(const std::exception &E)
        {
            if (dynamic_cast<const std::invalid_argument *>(&E))
                return CodeInvalidArgument;
            if (auto Http = dynamic_cast<const SysMLv2::API::EXCEPTIONS::HTTPException *>(&E))
                if (Http->httpErrorCode() == 401)
                    return CodeUnauthorized;
            return CodeBackendError;
        }

        Failure failure(int Code, const std::string &Message)
        {
            return Failure{Code, lossyUtf8(Message)};
        }

        // Port of check() in ffi.rs: code 2 (not logged in) and 6 (HTTP 401) are Unauthorized, everything else Failed;
        // code 3 is NotFound where the caller asks for it (connectTwin). An empty message gets a default.
        BackendError makeError(const Failure &Error, bool NotFoundIsKind = false)
        {
            std::string Message = Error.Message;
            // "not found" of connectTwin carries the message of the facade as it is (ffi.rs: NotFound(r.message))
            const bool AsIs = NotFoundIsKind && Error.Code == CodeNotFound;
            if (Message.empty() && !AsIs)
            {
                // a session with an application key gives only the detail of the server's answer, often none
                Message = Error.Code == CodeUnauthorized ? "the server answered HTTP 401"
                                                         : "backend error (code " + std::to_string(Error.Code) + ")";
            }
            BackendError::Kind Kind = BackendError::Kind::Failed;
            if (NotFoundIsKind && Error.Code == CodeNotFound)
                Kind = BackendError::Kind::NotFound;
            else if (Error.Code == CodeNotLoggedIn || Error.Code == CodeUnauthorized)
                Kind = BackendError::Kind::Unauthorized;
            return BackendError{Kind, std::move(Message)};
        }

        // The last line of defence of every public method: whatever escapes the body (including a bad_alloc while an
        // error message is built) becomes an error result.
        template <typename R, typename F>
        R safely(F &&Body) noexcept
        {
            try
            {
                return Body();
            }
            catch (...)
            {
                try
                {
                    return R::fail(BackendError{BackendError::Kind::Failed, "unknown C++ exception"});
                }
                catch (...)
                {
                    std::terminate(); // not even an error value can be built: nothing sensible is left to do
                }
            }
        }

        // One element of the model. One element that cannot be serialized must not fail the whole call: it is passed
        // on with an empty initial value, which the twin logic rejects (classify), logs and counts as skipped.
        TwinElement toTwinElement(const std::string &Path, const DigitalTwin::Communication::ValueEntity &Value)
        {
            TwinElement Element;
            Element.Path = lossyUtf8(Path);
            try
            {
                Element.InitialJson = lossyUtf8(Value.getJson());
            }
            catch (...)
            {
                Element.InitialJson.clear();
            }
            return Element;
        }

        // A value entity that carries a given time_point instead of the current time (the entities of the
        // library set it to "now" and have no setter; the member is protected).
        template <typename Entity>
        struct TimedEntity : Entity
        {
            template <typename... Args>
            explicit TimedEntity(Clock::time_point TimePoint, Args &&...Arguments)
                : Entity(std::forward<Args>(Arguments)...)
            {
                this->Timepoint = TimePoint;
            }
        };

        // The value payload ({"time_point": ..., "value": ...}, the getJson() of the value entity of the type) of a
        // changed variable, with the given time_point. Empty if the value cannot be put in a payload: an integer
        // beyond the range of IntegerValueEntity (int) would be cut off, which is worse than not publishing it.
        std::optional<std::string> valuePayload(const DigitalTwin::Model::VariableValue &Value,
                                                Clock::time_point TimePoint)
        {
            using namespace DigitalTwin::Communication;
            namespace Codec = DigitalTwin::Model::ValueCodec;
            using DigitalTwin::Model::ValueType;
            switch (Value.type)
            {
            case ValueType::Real: {
                double V = 0;
                if (Codec::decodeReal(Value, V))
                    return TimedEntity<RealValueEntity>(TimePoint, Codec::finiteOrZero(V)).getJson();
                break;
            }
            case ValueType::Integer: {
                int64_t V = 0;
                if (Codec::decodeInteger(Value, V) && V >= std::numeric_limits<int>::min() &&
                    V <= std::numeric_limits<int>::max())
                    return TimedEntity<IntegerValueEntity>(TimePoint, static_cast<int>(V)).getJson();
                break;
            }
            case ValueType::Boolean: {
                bool V = false;
                if (Codec::decodeBoolean(Value, V))
                    return TimedEntity<BooleanValueEntity>(TimePoint, V).getJson();
                break;
            }
            case ValueType::Rational: {
                int64_t N = 0, D = 1;
                if (Codec::decodeRational(Value, N, D) && D != 0)
                    return TimedEntity<RationalValueEntity>(TimePoint, static_cast<long>(N), static_cast<long>(D))
                        .getJson();
                break;
            }
            case ValueType::Complex: {
                double Re = 0, Im = 0;
                if (Codec::decodeComplex(Value, Re, Im))
                    return TimedEntity<ComplexValueEntity>(TimePoint, Codec::finiteOrZero(Re), Codec::finiteOrZero(Im))
                        .getJson();
                break;
            }
            case ValueType::String: {
                std::string V;
                if (Codec::decodeString(Value, V))
                    return TimedEntity<StringValueEntity>(TimePoint, std::move(V)).getJson();
                break;
            }
            }
            return std::nullopt;
        }

        // Logging must never throw out of updateVariable (the model is already updated at that point).
        void logDerivedProblem(const std::string &Path, const char *Reason) noexcept
        {
            try
            {
                DT_LOG_WARN() << "Derived value of " << Path << " is not published: " << Reason;
            }
            catch (...)
            {
            }
        }

        // The derived values of an update as (variable path, value payload): every change of the result except the
        // variable the client addressed (derived == false), with the time_point of the triggering payload, or
        // `ReceivedAt` if it has none. A change without a valid payload is left out (and named in the log).
        std::vector<std::pair<std::string, std::string>> derivedPayloads(
            const DigitalTwin::Model::UpdateResult &Update, Clock::time_point ReceivedAt)
        {
            std::vector<std::pair<std::string, std::string>> Payloads;
            const auto TimePoint = Update.timePoint.value_or(ReceivedAt);
            for (const auto &Change : Update.changes)
            {
                if (!Change.derived)
                    continue;
                try
                {
                    if (auto Json = valuePayload(Change.value, TimePoint))
                        Payloads.emplace_back(Change.path, std::move(*Json));
                    else
                        logDerivedProblem(Change.path, "no valid payload");
                }
                catch (const std::exception &E)
                {
                    logDerivedProblem(Change.path, E.what());
                }
                catch (...)
                {
                    logDerivedProblem(Change.path, "unknown error");
                }
            }
            return Payloads;
        }

        boost::uuids::uuid parseUuid(const std::string &Text)
        {
            return boost::uuids::string_generator()(Text);
        }

        // ---------------------------------------------------------------------------------------------
        // History
        // ---------------------------------------------------------------------------------------------

        // The messages of the store never contain the database URL or the password.
        void logHistory(const std::string &Message)
        {
            try
            {
                DT_LOG_INFO() << "[history] " << Message;
            }
            catch (...)
            {
            }
        }

        // Failures of the history are warnings (the twin keeps running without it).
        void logHistoryWarning(const std::string &Message)
        {
            try
            {
                DT_LOG_WARN() << "[history] " << Message;
            }
            catch (...)
            {
            }
        }

        // The store while it accepts rows, nullptr if none was configured or it is shut down.
        std::shared_ptr<History::DigitalTwinStore> currentStore()
        {
            std::lock_guard Lock(globalState().Mutex);
            return globalState().StoreShutDown ? nullptr : globalState().HistoryStore;
        }

        Clock::time_point fromMillis(int64_t Milliseconds)
        {
            if (Milliseconds <= 0)
                return Clock::now();
            return Clock::time_point(
                std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(Milliseconds)));
        }

        // Registers the twin in the store (a database call that may take a while). Never throws.
        std::optional<History::TwinRegistration> tryRegister(History::DigitalTwinStore &Store, const ModelEntry &Entry,
                                                             bool ReadLastState = true)
        {
            try
            {
                return Store.registerTwin(Entry.ProjectIdText, Entry.TwinIdText, Entry.TwinName, Entry.CommitIdText,
                                          Entry.Tree, ReadLastState);
            }
            catch (const std::exception &E)
            {
                logHistoryWarning("registering twin " + Entry.TwinIdText +
                           " failed, it runs without history for now: " + E.what());
            }
            catch (...)
            {
                logHistoryWarning("registering twin " + Entry.TwinIdText + " failed, it runs without history for now");
            }
            return std::nullopt;
        }

        // Writes a checkpoint of the current state of the model. The caller holds Entry.ModelMutex: the snapshot
        // and the enqueue happen under it, so that no update falls between them. Never throws.
        bool writeCheckpoint(ModelEntry &Entry, History::DigitalTwinStore &Store, History::CheckpointReason Reason,
                             Clock::time_point TakenAt)
        {
            if (!Entry.Registered)
                return false;
            try
            {
                const auto Snapshot = Entry.Model->snapshotState();
                const bool Accepted = Store.enqueueCheckpoint(Entry.VersionNo, Reason, TakenAt, Snapshot);
                if (Accepted)
                    Entry.ChangedSinceCheckpoint = false;
                return Accepted;
            }
            catch (const std::exception &E)
            {
                logHistoryWarning(std::string("writing a checkpoint failed: ") + E.what());
            }
            catch (...)
            {
                logHistoryWarning("writing a checkpoint failed");
            }
            return false;
        }

        // A twin that the store does not know (the database was down when it was loaded): the housekeeping thread
        // tries again to register it, at most every 30 seconds, so that updateVariable never makes a blocking
        // database call. On success a load checkpoint of the current state is written (the state is not restored:
        // the model has moved on). The registration runs without the model mutex, which is released and taken
        // again; the updates in between are in the checkpoint.
        void retryRegistration(ModelEntry &Entry, History::DigitalTwinStore &Store,
                               std::unique_lock<std::mutex> &ModelLock)
        {
            if (Entry.TwinIdText.empty())
                return; // the twin was loaded before the store existed: there is nothing to register
            if (Entry.RegistrationInProgress || std::chrono::steady_clock::now() < Entry.NextRegistrationAttempt)
                return;
            Entry.RegistrationInProgress = true;
            ModelLock.unlock();
            const auto Registration = tryRegister(Store, Entry, false); // the state is not restored here
            ModelLock.lock();
            Entry.RegistrationInProgress = false;
            Entry.NextRegistrationAttempt = std::chrono::steady_clock::now() + RegistrationRetry;
            if (!Registration || Entry.Retired)
                return;
            Entry.Registered = true;
            Entry.VersionNo = Registration->VersionNo;
            logHistory("twin " + Entry.TwinIdText + " is registered now");
            writeCheckpoint(Entry, Store, History::CheckpointReason::Load, Clock::now());
        }

        // The history of one update: the change set, then a checkpoint if one is due. The caller holds the model
        // mutex.
        void recordHistory(ModelEntry &Entry, History::DigitalTwinStore &Store,
                           const DigitalTwin::Model::UpdateResult &Update, Clock::time_point ReceivedAt)
        {
            try
            {
                if (!Entry.Registered)
                    return; // not recorded; the registration is retried by the housekeeping thread
                if (!Update.changes.empty())
                {
                    Store.enqueueChanges(Entry.VersionNo, Update.changes, ReceivedAt,
                                         Update.timePoint.value_or(ReceivedAt));
                    Entry.ChangedSinceCheckpoint = true;
                }
                if (const auto Reason = Store.checkpointDue(Entry.VersionNo, ReceivedAt))
                    writeCheckpoint(Entry, Store, *Reason, ReceivedAt);
            }
            catch (const std::exception &E)
            {
                logHistoryWarning(std::string("recording an update failed: ") + E.what());
            }
            catch (...)
            {
                logHistoryWarning("recording an update failed");
            }
        }

        // The model is replaced or released: a final checkpoint if it changed, then the entry records nothing and
        // refuses updates. Whatever it did before is queued in the store before this returns, so a registration that
        // follows can wait for it. Returns true if this call retired it.
        bool retireEntry(ModelEntry &Entry, History::DigitalTwinStore *Store)
        {
            std::lock_guard Lock(Entry.ModelMutex);
            if (Entry.Retired)
                return false;
            if (Store && Entry.Registered && Entry.ChangedSinceCheckpoint)
                writeCheckpoint(Entry, *Store, History::CheckpointReason::Shutdown, Clock::now());
            Entry.Retired = true;
            return true;
        }

        // Undoes retireEntry if the load that retired the entry fails and the entry stays in use.
        // Only an entry that is still the one of the map is un-retired: if the twin was released meanwhile, the
        // entry stays retired.
        struct Retiree
        {
            std::shared_ptr<ModelEntry> Entry;
            boost::uuids::uuid TwinId{};
            bool Keep = false;
            ~Retiree()
            {
                if (!Entry || Keep)
                    return;
                try
                {
                    bool InMap = false;
                    {
                        std::lock_guard Lock(globalState().Mutex);
                        const auto It = globalState().Models.find(TwinId);
                        InMap = It != globalState().Models.end() && It->second == Entry;
                    }
                    if (InMap)
                    {
                        std::lock_guard Lock(Entry->ModelMutex);
                        Entry->Retired = false;
                    }
                }
                catch (...)
                {
                }
            }
        };

        // One pass of the housekeeping thread: checkpoints that are due although nothing changed (a new month, a
        // gap), and the registration of twins that the store does not know, for every loaded twin.
        void housekeepingPass()
        {
            const auto Store = currentStore();
            if (!Store)
                return;
            std::vector<std::shared_ptr<ModelEntry>> Entries;
            {
                std::lock_guard Lock(globalState().Mutex);
                for (const auto &Model : globalState().Models)
                    Entries.push_back(Model.second);
            }
            const auto Now = Clock::now();
            for (const auto &Entry : Entries)
            {
                std::unique_lock Lock(Entry->ModelMutex);
                if (Entry->Retired)
                    continue;
                if (!Entry->Registered)
                {
                    retryRegistration(*Entry, *Store, Lock);
                    continue;
                }
                if (const auto Reason = Store->checkpointDue(Entry->VersionNo, Now))
                    writeCheckpoint(*Entry, *Store, *Reason, Now);
            }
        }

        void housekeepingLoop()
        {
            std::unique_lock Lock(globalState().HousekeepingMutex);
            while (!globalState().HousekeepingStop)
            {
                globalState().HousekeepingWake.wait_for(Lock, HousekeepingPeriod, [] { return globalState().HousekeepingStop; });
                if (globalState().HousekeepingStop)
                    break;
                Lock.unlock();
                try
                {
                    housekeepingPass();
                }
                catch (const std::exception &E)
                {
                    logHistoryWarning(std::string("housekeeping failed: ") + E.what());
                }
                catch (...)
                {
                    logHistoryWarning("housekeeping failed");
                }
                Lock.lock();
            }
        }

        // ---------------------------------------------------------------------------------------------
        // Sessions
        // ---------------------------------------------------------------------------------------------

        // The session objects of both login methods are built the same way: only the way the communication
        // service gets its bearer token differs.
        std::shared_ptr<Session> newSession(const std::string &Url, std::uint16_t Port)
        {
            auto NewOne = std::make_shared<Session>();
            NewOne->Communication = std::make_unique<DigitalTwin::Backend::Communication::CommunicationService>(
                Url, static_cast<unsigned int>(Port), "");
            return NewOne;
        }

        // Adds the manager and replaces the current session (the old one is destroyed outside the lock).
        void installSession(std::shared_ptr<Session> NewOne)
        {
            NewOne->Manager = std::make_unique<DigitalTwin::DigitalTwinManager>(NewOne->Communication.get(),
                                                                                &NewOne->Mqtt, false);
            std::shared_ptr<Session> Previous;
            {
                std::lock_guard Lock(globalState().Mutex);
                Previous = std::move(globalState().Current);
                globalState().Current = std::move(NewOne);
            }
        }

        // The twin entity of the project listing (the server has no endpoint for a single twin: list the twins of the
        // project and pick one, like DigitalTwinManager::downloadDigitalTwin). nullptr if there is none.
        std::shared_ptr<SysMLv2::REST::DigitalTwin> findTwin(Session &Current, const boost::uuids::uuid &ProjectId,
                                                             const boost::uuids::uuid &TwinId)
        {
            for (const auto &Candidate : Current.Communication->getAllDigitalTwinsForProjectWithId(ProjectId))
                if (Candidate && Candidate->getId() == TwinId)
                    return Candidate;
            return nullptr;
        }

        std::unique_lock<std::mutex> lockLoadMutexOf(const boost::uuids::uuid &TwinId,
                                                     std::shared_ptr<std::mutex> &Holder)
        {
            {
                std::lock_guard Lock(globalState().Mutex);
                auto &Slot = globalState().LoadLocks[TwinId];
                if (!Slot)
                    Slot = std::make_shared<std::mutex>();
                Holder = Slot;
            }
            return std::unique_lock<std::mutex>(*Holder);
        }

        // Port of facade_load_twin. Returns the loaded twin or a Failure; `KeySession` tells which kind of session
        // the failing request used (for the wording of a 401).
        std::pair<std::optional<TwinInfo>, Failure> loadTwinImpl(const std::string &ProjectIdText,
                                                                 const std::string &TwinIdText)
        {
            auto Fail = [](int Code, const std::string &Message) {
                return std::make_pair(std::optional<TwinInfo>{}, failure(Code, Message));
            };
            bool KeySession = false;
            try
            {
                const auto ProjectId = parseUuid(ProjectIdText);
                const auto TwinId = parseUuid(TwinIdText);

                std::shared_ptr<Session> Current;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    Current = globalState().Current;
                }
                if (!Current)
                    return Fail(CodeNotLoggedIn, "not logged in to the backend");
                KeySession = Current->UsesApplicationKey;

                const auto Twin = findTwin(*Current, ProjectId, TwinId);
                if (!Twin)
                    return Fail(CodeNotFound, "the project has no digital twin with this id");

                auto Entry = std::make_shared<ModelEntry>();
                Entry->Owner = Current;
                Entry->Model = std::make_unique<DigitalTwin::Model::DigitalTwinModel>(Twin, Current->Manager.get());
                const std::string Name = Entry->Model->digitalTwinName();
                try
                {
                    Entry->LoadedCommit = boost::uuids::to_string(Entry->Model->commitId());
                }
                catch (const std::exception &)
                {
                    Entry->LoadedCommit.clear();
                }

                // History: register the twin and its commit; for a commit that was loaded before, the last stored
                // state goes into the model BEFORE the initial values are read, so that the twin logic publishes the
                // restored values. A store that does not answer must not keep the twin from loading.
                const auto Store = currentStore();
                // A load of a twin that is already loaded replaces its model. Two loads of the same twin must not
                // interleave (one could swap in a model and the other drop it unnoticed), so the section from here to
                // the swap is serialised per twin. The slow part, building the model, is already behind us.
                std::shared_ptr<std::mutex> LoadMutex;
                auto LoadLock = lockLoadMutexOf(TwinId, LoadMutex);

                // The old model is retired first: its final checkpoint is queued, and nothing it does afterwards is
                // recorded. If it is of the same commit, its (now frozen) state is the state of the twin: the new model
                // is restored from it, and the store need neither wait for its queue nor read the database. Otherwise
                // the state comes from the database, after registerTwin has waited for the queue to drain.
                Retiree Retired;
                Retired.TwinId = TwinId;
                std::shared_ptr<ModelEntry> Old;
                if (Store)
                {
                    {
                        std::lock_guard Lock(globalState().Mutex);
                        const auto Existing = globalState().Models.find(TwinId);
                        if (Existing != globalState().Models.end())
                            Old = Existing->second;
                    }
                    if (Old && retireEntry(*Old, Store.get()))
                        Retired.Entry = Old;
                }
                if (Store)
                {
                    try
                    {
                        Entry->ProjectIdText = boost::uuids::to_string(Entry->Model->projectId());
                        Entry->TwinIdText = boost::uuids::to_string(TwinId);
                        Entry->CommitIdText = boost::uuids::to_string(Entry->Model->commitId());
                        Entry->TwinName = Name;
                        Entry->Tree = Entry->Model->getModelTree();

                        bool RestoredFromOld = false;
                        if (Old && boost::uuids::to_string(Old->Model->commitId()) == Entry->CommitIdText)
                        {
                            std::vector<DigitalTwin::Model::VariableState> Frozen;
                            {
                                std::lock_guard Lock(Old->ModelMutex); // retired: it cannot change any more
                                Frozen = Old->Model->snapshotState();
                            }
                            const auto Applied = Entry->Model->restoreState(Frozen);
                            RestoredFromOld = true;
                            logHistory("twin " + Entry->TwinIdText + ": " + std::to_string(Applied) + " of " +
                                       std::to_string(Frozen.size()) + " values taken over from the replaced model");
                        }

                        if (const auto Registration = tryRegister(*Store, *Entry, !RestoredFromOld))
                        {
                            Entry->Registered = true;
                            Entry->VersionNo = Registration->VersionNo;
                            if (Registration->KnownCommit && !RestoredFromOld)
                            {
                                const auto Applied = Entry->Model->restoreState(Registration->LastState);
                                logHistory("twin " + Entry->TwinIdText + ": restored " + std::to_string(Applied) +
                                           " of " + std::to_string(Registration->LastState.size()) + " stored values");
                            }
                        }
                        else
                        {
                            Entry->NextRegistrationAttempt = {}; // the next housekeeping pass tries again
                        }
                    }
                    catch (const std::exception &E)
                    {
                        Entry->Registered = false;
                        Entry->NextRegistrationAttempt = {};
                        logHistoryWarning(std::string("the twin runs without history for now: ") + E.what());
                    }
                }

                const auto Elements = Entry->Model->getElementValueEntities();

                TwinInfo Info;
                Info.Name = lossyUtf8(Name);
                for (const auto &[Path, Value] : Elements)
                {
                    if (!Value)
                        continue;
                    Info.Elements.push_back(toTwinElement(Path, *Value));
                }

                // The state of the model after the restore is the first checkpoint of this load. (The entry is not
                // published yet, so nobody else uses it.)
                if (Store && Entry->Registered)
                    writeCheckpoint(*Entry, *Store, History::CheckpointReason::Load, Clock::now());

                std::shared_ptr<ModelEntry> Replaced;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    auto It = globalState().Models.find(TwinId);
                    if (It != globalState().Models.end())
                    {
                        Replaced = std::move(It->second);
                        It->second = std::move(Entry);
                    }
                    else
                    {
                        globalState().Models.emplace(TwinId, std::move(Entry));
                    }
                }
                Retired.Keep = true;
                return std::make_pair(std::optional<TwinInfo>(std::move(Info)), Failure{});
            }
            catch (const std::exception &E)
            {
                return Fail(codeFor(E), describe(E, KeySession));
            }
            catch (...)
            {
                return Fail(CodeUnknownError, "unknown C++ exception");
            }
        }
    } // namespace

    // -------------------------------------------------------------------------------------------------------------
    // Sessions
    // -------------------------------------------------------------------------------------------------------------

    BackendStatus FacadeBackend::login(const std::string &Url, std::uint16_t Port, const Credentials &Login)
    {
        return safely<BackendStatus>([&]() -> BackendStatus {
            try
            {
                auto NewOne = newSession(Url, Port);
                if (Login.isApplicationKey())
                {
                    // The key is registered for redaction BEFORE the communication service sees it, so that the
                    // message of an exception from setApplicationKey is covered as well.
                    {
                        std::lock_guard Lock(globalState().KeysMutex);
                        auto &Keys = globalState().ApplicationKeys;
                        if (std::find(Keys.begin(), Keys.end(), Login.ApplicationKey) == Keys.end())
                            Keys.push_back(Login.ApplicationKey);
                    }
                    // no request: the key is the bearer token
                    NewOne->Communication->setApplicationKey(Login.ApplicationKey);
                    NewOne->UsesApplicationKey = true;
                }
                else
                {
                    NewOne->Communication->setUserForLoginInBackend(Login.Username, Login.Password);
                }
                installSession(std::move(NewOne));
                return backendOk();
            }
            catch (const std::exception &E)
            {
                return BackendStatus::fail(makeError(failure(codeFor(E), describe(E))));
            }
            catch (...)
            {
                return BackendStatus::fail(makeError(failure(CodeUnknownError, "unknown C++ exception")));
            }
        });
    }

    BackendResult<TwinInfo> FacadeBackend::loadTwin(const Uuid &ProjectId, const Uuid &TwinId)
    {
        return safely<BackendResult<TwinInfo>>([&]() -> BackendResult<TwinInfo> {
            auto [Info, Error] = loadTwinImpl(ProjectId, TwinId);
            if (!Info)
                return BackendResult<TwinInfo>::fail(makeError(Error));
            return BackendResult<TwinInfo>::ok(std::move(*Info));
        });
    }

    // Connect request: republish the state of a twin that is loaded, or load it. See TwinBackend::connectTwin.
    BackendResult<TwinConnection> FacadeBackend::connectTwin(const Uuid &ProjectIdText, const Uuid &TwinIdText,
                                                             ConnectMode Mode)
    {
        return safely<BackendResult<TwinConnection>>([&]() -> BackendResult<TwinConnection> {
            using Result = BackendResult<TwinConnection>;
            auto Fail = [](int Code, const std::string &Message) {
                return Result::fail(makeError(failure(Code, Message), true));
            };
            auto Load = [&]() -> Result {
                auto [Info, Error] = loadTwinImpl(ProjectIdText, TwinIdText);
                if (!Info)
                    return Result::fail(makeError(Error, true));
                return Result::ok(TwinConnection{std::move(*Info), ConnectOutcome{ConnectOutcome::Kind::Loaded, {}}});
            };
            auto NotLoaded = []() {
                return Result::ok(TwinConnection{TwinInfo{}, ConnectOutcome{ConnectOutcome::Kind::NotLoaded, {}}});
            };
            bool KeySession = false;
            try
            {
                if (Mode == ConnectMode::Reload)
                    return Load();
                const auto ProjectId = parseUuid(ProjectIdText);
                const auto TwinId = parseUuid(TwinIdText);

                std::shared_ptr<ModelEntry> Entry;
                std::shared_ptr<Session> Current;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    const auto It = globalState().Models.find(TwinId);
                    if (It != globalState().Models.end())
                        Entry = It->second;
                    Current = globalState().Current;
                }
                if (!Entry)
                {
                    if (Mode == ConnectMode::Republish)
                        return NotLoaded();
                    return Load();
                }

                // Does the twin still reference the commit the model was built from? A failing check does not reload:
                // the current state is published and the reason is passed on.
                std::string CheckFailure;
                if (Mode == ConnectMode::Auto)
                {
                    if (!Current)
                        return Fail(CodeNotLoggedIn, "not logged in to the backend");
                    KeySession = Current->UsesApplicationKey;
                    try
                    {
                        const auto Twin = findTwin(*Current, ProjectId, TwinId);
                        if (!Twin)
                            return Fail(CodeNotFound, "the project has no digital twin with this id");
                        else if (!Twin->referencedCommit() || Entry->LoadedCommit.empty())
                            CheckFailure = "the commit of the twin is not known";
                        else if (boost::uuids::to_string(Twin->referencedCommit()->getId()) != Entry->LoadedCommit)
                            return Load(); // a new commit: load again, as before
                    }
                    catch (const std::exception &E)
                    {
                        if (codeFor(E) == CodeUnauthorized)
                            return Fail(CodeUnauthorized, describe(E, KeySession));
                        CheckFailure = describe(E, KeySession);
                        if (CheckFailure.empty())
                            CheckFailure = "the check of the commit failed";
                    }
                }

                // The decision "loaded or not" and the read of the values are made under the load mutex of the twin, so
                // that a concurrent load cannot swap the model meanwhile; a model that was released or replaced
                // since the lookup is no longer "loaded".
                TwinInfo Info;
                bool Republished = false;
                {
                    std::shared_ptr<std::mutex> LoadMutex;
                    auto LoadLock = lockLoadMutexOf(TwinId, LoadMutex);
                    {
                        std::lock_guard Lock(globalState().Mutex);
                        const auto It = globalState().Models.find(TwinId);
                        Entry = It == globalState().Models.end() ? nullptr : It->second;
                    }
                    if (Entry)
                    {
                        std::lock_guard ModelLock(Entry->ModelMutex); // the model is not thread safe
                        if (!Entry->Retired)
                        {
                            // The current values of the model, as the load reads them (payloads carry the time of this
                            // call). No checkpoint, nothing else of the entry is touched.
                            Info.Name = lossyUtf8(Entry->Model->digitalTwinName());
                            for (const auto &[Path, Value] : Entry->Model->getElementValueEntities())
                            {
                                if (!Value)
                                    continue;
                                Info.Elements.push_back(toTwinElement(Path, *Value));
                            }
                            Republished = true;
                        }
                    }
                }
                if (!Republished)
                {
                    if (Mode == ConnectMode::Republish)
                        return NotLoaded();
                    return Load();
                }
                ConnectOutcome Outcome;
                if (CheckFailure.empty())
                    Outcome.OutcomeKind = ConnectOutcome::Kind::Republished;
                else
                {
                    Outcome.OutcomeKind = ConnectOutcome::Kind::RepublishedUnchecked;
                    Outcome.Reason = lossyUtf8(CheckFailure);
                }
                return Result::ok(TwinConnection{std::move(Info), std::move(Outcome)});
            }
            catch (const std::exception &E)
            {
                return Fail(codeFor(E), describe(E, KeySession));
            }
            catch (...)
            {
                return Fail(CodeUnknownError, "unknown C++ exception");
            }
        });
    }

    // -------------------------------------------------------------------------------------------------------------
    // Test/diagnostic support
    // -------------------------------------------------------------------------------------------------------------

    // No Structura server needed: one value entity per type, serialized by the same getJson() the model uses, so the
    // tests can check the C++ -> classify contract offline.
    std::vector<TwinElement> facadeSampleInitialValues()
    {
        std::vector<TwinElement> Out;
        try
        {
            using namespace DigitalTwin::Communication;
            auto Add = [&Out](const char *Path, const ValueEntity &Value) {
                TwinElement Element;
                Element.Path = Path;
                Element.InitialJson = lossyUtf8(Value.getJson());
                Out.push_back(std::move(Element));
            };
            Add("real", RealValueEntity(1.5));
            Add("real_zero", RealValueEntity(0.0));
            Add("integer", IntegerValueEntity(-7));
            Add("boolean", BooleanValueEntity(true));
            Add("complex", ComplexValueEntity(1.0, -2.5));
            Add("rational", RationalValueEntity(2L, 6L));
            Add("positive", PositiveValueEntity(3u));
            Add("string", StringValueEntity(std::string("hello")));
            Add("string_empty", StringValueEntity(std::string()));
        }
        catch (...)
        {
            // a partial list makes the offline test fail on its element count
        }
        return Out;
    }

    // Runs derivedPayloads (what updateVariable does with the changes of an update) over a hand-built UpdateResult.
    std::vector<TwinElement> facadeSampleDerivedPayloads(std::int64_t ArrivalMs, std::int64_t TriggerMs)
    {
        std::vector<TwinElement> Out;
        try
        {
            using DigitalTwin::Model::ValueType;
            using DigitalTwin::Model::VariableChange;
            using DigitalTwin::Model::VariableValue;
            namespace Codec = DigitalTwin::Model::ValueCodec;
            DigitalTwin::Model::UpdateResult Update;
            if (TriggerMs > 0)
                Update.timePoint = fromMillis(TriggerMs);
            auto Add = [&Update](const char *Path, VariableValue Value, bool Derived = true) {
                Update.changes.push_back(VariableChange{Path, std::move(Value), Derived});
            };
            VariableValue IntegerText;
            IntegerText.type = ValueType::Integer;
            IntegerText.text = "123456";
            Add("addressed", Codec::encodeReal(9.0), false); // never part of the result
            Add("real", Codec::encodeReal(1.5));
            Add("integer", Codec::encodeInteger(-7));
            Add("integer_text", IntegerText); // stored as text, within the range of int
            Add("integer_large", Codec::encodeInteger(int64_t{1} << 40));
            Add("boolean", Codec::encodeBoolean(true));
            Add("complex", Codec::encodeComplex(1.0, -2.5));
            Add("rational", Codec::encodeRational(2, 6));
            Add("rational_negative", Codec::encodeRational(-3, 4));
            Add("string", Codec::encodeString("hello"));
            Add("string_invalid_utf8", Codec::encodeString("bad\xff!"));
            Add("string_fraction", Codec::encodeString("1/2"));
            Add("string_fraction_zero", Codec::encodeString("5/0"));
            for (const auto &[Path, Json] : derivedPayloads(Update, fromMillis(ArrivalMs)))
                Out.push_back(TwinElement{lossyUtf8(Path), lossyUtf8(Json)});
        }
        catch (...)
        {
            // a partial list makes the offline test fail on its element count
        }
        return Out;
    }

    // -------------------------------------------------------------------------------------------------------------
    // Models
    // -------------------------------------------------------------------------------------------------------------

    BackendResult<std::vector<TwinElement>> FacadeBackend::registerFunction(const Uuid &TwinIdText,
                                                                            const std::string &RequestJson)
    {
        return safely<BackendResult<std::vector<TwinElement>>>([&]() -> BackendResult<std::vector<TwinElement>> {
            using Result = BackendResult<std::vector<TwinElement>>;
            auto Fail = [](int Code, const std::string &Message) { return Result::fail(makeError(failure(Code, Message))); };
            try
            {
                const auto TwinId = parseUuid(TwinIdText);
                std::shared_ptr<ModelEntry> Entry;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    auto It = globalState().Models.find(TwinId);
                    if (It != globalState().Models.end())
                        Entry = It->second;
                }
                if (!Entry)
                    return Fail(CodeNotFound, "no model loaded for this digital twin");

                DigitalTwin::Communication::FunctionRegistrationRequest Request{RequestJson};

                // DigitalTwinModel::registerFunction splits the name and indexes parts.size() - 1; an empty name
                // would underflow there, so it is rejected here.
                const auto QualifiedName = Request.getQualifiedName();
                const auto Parts = CPSBASELIB::STD_EXTENTION::StringExtention::splitString(
                    CPSBASELIB::STD_EXTENTION::StringExtention::replaceAll(QualifiedName, "::", "/"), '/');
                if (Parts.empty())
                    return Fail(CodeInvalidArgument, "the qualified name of the function is empty");

                std::lock_guard Lock(Entry->ModelMutex);
                // Like updateVariable: a model that a reload is replacing must not report a delta, the new model would
                // not have the function.
                if (Entry->Retired)
                    return Fail(CodeNotFound, "the model of this digital twin was replaced or released");
                // The delta: the elements this registration created (paths relative to the twin name).
                const auto Delta = Entry->Model->registerFunction(&Request);
                std::vector<TwinElement> Elements;
                for (const auto &[Path, Value] : Delta)
                {
                    if (!Value)
                        continue;
                    Elements.push_back(toTwinElement(Path, *Value));
                }
                return Result::ok(std::move(Elements));
            }
            catch (const std::exception &E)
            {
                return Fail(codeFor(E), describe(E));
            }
            catch (...)
            {
                return Fail(CodeUnknownError, "unknown C++ exception");
            }
        });
    }

    BackendStatus FacadeBackend::releaseTwin(const Uuid &TwinIdText)
    {
        return safely<BackendStatus>([&]() -> BackendStatus {
            try
            {
                const auto TwinId = parseUuid(TwinIdText);
                std::shared_ptr<ModelEntry> Removed;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    auto It = globalState().Models.find(TwinId);
                    if (It != globalState().Models.end())
                    {
                        Removed = std::move(It->second);
                        globalState().Models.erase(It);
                    }
                }
                // Not needed to rebuild the state (the rows after the last checkpoint are part of it), but it keeps
                // the replay short.
                if (Removed)
                {
                    const auto Store = currentStore();
                    retireEntry(*Removed, Store.get());
                }
                return backendOk();
            }
            catch (const std::exception &E)
            {
                return BackendStatus::fail(makeError(failure(codeFor(E), describe(E))));
            }
            catch (...)
            {
                return BackendStatus::fail(makeError(failure(CodeUnknownError, "unknown C++ exception")));
            }
        });
    }

    BackendResult<UpdateOutcome> FacadeBackend::updateVariable(const Uuid &TwinIdText, const std::string &Path,
                                                               const std::string &PayloadJson,
                                                               std::int64_t ReceivedAtMs, bool Derive)
    {
        return safely<BackendResult<UpdateOutcome>>([&]() -> BackendResult<UpdateOutcome> {
            using Result = BackendResult<UpdateOutcome>;
            auto Fail = [](int Code, const std::string &Message) { return Result::fail(makeError(failure(Code, Message))); };
            try
            {
                const auto TwinId = parseUuid(TwinIdText);
                std::shared_ptr<ModelEntry> Entry;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    auto It = globalState().Models.find(TwinId);
                    if (It != globalState().Models.end())
                        Entry = It->second;
                }
                if (!Entry)
                    return Fail(CodeNotFound, "no model loaded for this digital twin");

                const auto ReceivedAt = fromMillis(ReceivedAtMs);
                const auto Store = currentStore();

                DigitalTwin::Model::UpdateResult Update;
                {
                    std::lock_guard ModelLock(Entry->ModelMutex); // the model is not thread safe
                    if (Entry->Retired)
                        return Fail(CodeNotFound, "the model of this digital twin was replaced or released");
                    Update = Entry->Model->updateVariable(Path, PayloadJson);
                    // The change set is queued under the same lock, so the queue order is the order of the updates.
                    if (Store)
                        recordHistory(*Entry, *Store, Update, ReceivedAt);
                }
                // From here on the model is not touched: the payloads are built without the model mutex.
                // The variables the model changed besides the addressed one (UpdateResult::changes with derived ==
                // true), as value payloads. The paths are variable paths; the twin logic maps them to the topics of the
                // published interface. Variables that are reachable under several paths are reported under each of them
                // (not filtered with dropAliasChanges: every path is a topic of its own, and the history records them
                // all as well). Not built at all if the server does not publish them.
                UpdateOutcome Outcome;
                if (Derive)
                {
                    for (auto &[VariablePath, Json] : derivedPayloads(Update, ReceivedAt))
                        Outcome.Derived.push_back(TwinElement{lossyUtf8(VariablePath), lossyUtf8(Json)});
                }
                // The functions this update triggered (path relative to the twin name, payload JSON).
                for (const auto &[FunctionPath, Json] : Update.functionCalls)
                    Outcome.FunctionCalls.push_back(TwinElement{lossyUtf8(FunctionPath), lossyUtf8(Json)});
                return Result::ok(std::move(Outcome));
            }
            catch (const std::exception &E)
            {
                return Fail(codeFor(E), describe(E));
            }
            catch (...)
            {
                return Fail(CodeUnknownError, "unknown C++ exception");
            }
        });
    }

    // -------------------------------------------------------------------------------------------------------------
    // History store
    // -------------------------------------------------------------------------------------------------------------

    BackendStatus FacadeBackend::configureStore(const StoreSettings &Config)
    {
        return safely<BackendStatus>([&]() -> BackendStatus {
            try
            {
                History::StoreSettings Settings;
                Settings.DatabaseUrl = Config.DatabaseUrl;
                if (Settings.DatabaseUrl.empty())
                    return BackendStatus::fail(
                        makeError(failure(CodeInvalidArgument, "the history database url is empty")));
                Settings.RetentionDays = Config.RetentionDays;
                Settings.CheckpointIntervalSeconds = Config.CheckpointIntervalSeconds;
                if (Config.QueueCapacity != 0)
                    Settings.QueueCapacityRows = Config.QueueCapacity;
                if (Config.BatchSize != 0)
                    Settings.BatchSizeRows = Config.BatchSize;
                if (Config.FlushIntervalMs != 0)
                    Settings.FlushIntervalMs = Config.FlushIntervalMs;

                std::lock_guard Lock(globalState().Mutex);
                if (globalState().StoreConfigured)
                    return BackendStatus::fail(
                        makeError(failure(CodeInvalidArgument, "the history store is already configured")));
                // The constructor only starts the writer thread, it does not touch the database.
                auto Store = std::make_shared<History::DigitalTwinStore>(std::move(Settings));
                globalState().Housekeeper = std::thread([] { housekeepingLoop(); });
                globalState().HistoryStore = std::move(Store);
                globalState().StoreConfigured = true;
                return backendOk();
            }
            catch (const std::exception &E)
            {
                return BackendStatus::fail(makeError(failure(codeFor(E), describe(E))));
            }
            catch (...)
            {
                return BackendStatus::fail(makeError(failure(CodeUnknownError, "unknown C++ exception")));
            }
        });
    }

    StoreStats FacadeBackend::storeStats()
    {
        StoreStats Out{};
        try
        {
            std::shared_ptr<History::DigitalTwinStore> Store;
            {
                std::lock_guard Lock(globalState().Mutex);
                Store = globalState().HistoryStore;
            }
            if (!Store)
                return Out;
            const auto Stats = Store->stats();
            Out.Enabled = true;
            Out.Connected = Stats.Connected;
            Out.Pending = Stats.Pending;
            Out.Written = Stats.Written;
            Out.Dropped = Stats.Dropped;
            Out.Retries = Stats.Retries;
            Out.Checkpoints = Stats.Checkpoints;
        }
        catch (...)
        {
        }
        return Out;
    }

    BackendStatus FacadeBackend::shutdownStore(std::chrono::milliseconds Timeout)
    {
        return safely<BackendStatus>([&]() -> BackendStatus {
            try
            {
                // Like the u32 of the cxx bridge: negative is 0, beyond 49 days is the maximum.
                const auto Milliseconds = std::clamp<std::chrono::milliseconds::rep>(
                    Timeout.count(), 0, std::numeric_limits<std::uint32_t>::max());

                std::shared_ptr<History::DigitalTwinStore> Store;
                std::thread Housekeeper;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    if (!globalState().StoreConfigured || globalState().StoreShutdownStarted)
                        return backendOk();
                    globalState().StoreShutdownStarted = true;
                    Store = globalState().HistoryStore;
                    Housekeeper = std::move(globalState().Housekeeper);
                }

                // 1. The housekeeping thread, so that it does not write while the store goes down. State::Mutex is not
                //    held: the thread takes it.
                {
                    std::lock_guard Lock(globalState().HousekeepingMutex);
                    globalState().HousekeepingStop = true;
                }
                globalState().HousekeepingWake.notify_all();
                if (Housekeeper.joinable())
                    Housekeeper.join();

                // 2. A final checkpoint of every twin that changed since its last one.
                std::vector<std::shared_ptr<ModelEntry>> Entries;
                {
                    std::lock_guard Lock(globalState().Mutex);
                    for (const auto &Model : globalState().Models)
                        Entries.push_back(Model.second);
                }
                const auto Now = Clock::now();
                for (const auto &Entry : Entries)
                {
                    std::lock_guard Lock(Entry->ModelMutex);
                    if (!Entry->Retired && Entry->Registered && Entry->ChangedSinceCheckpoint)
                        writeCheckpoint(*Entry, *Store, History::CheckpointReason::Shutdown, Now);
                }

                // 3. The store writes out its queue within the timeout and stops.
                Store->shutdown(std::chrono::milliseconds(Milliseconds));
                {
                    std::lock_guard Lock(globalState().Mutex);
                    globalState().StoreShutDown = true;
                }
                return backendOk();
            }
            catch (const std::exception &E)
            {
                return BackendStatus::fail(makeError(failure(codeFor(E), describe(E))));
            }
            catch (...)
            {
                return BackendStatus::fail(makeError(failure(CodeUnknownError, "unknown C++ exception")));
            }
        });
    }
}
