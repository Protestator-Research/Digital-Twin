#include "Api/ApiService.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <openssl/crypto.h>
#include <openssl/rand.h>

// Drogon (and Trantor) after Asio: both include the Windows socket headers.
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/TcpConnection.h>
#include <trantor/utils/Logger.h>

#include "Api/Database.h"
#include "Api/HostLog.h"
#include "Api/Model.h"
#include "Api/Relay.h"
#include "Api/RequestHead.h"
#include "Api/Router.h"
#include "Logging/Log.h"
#include "Logging/Text.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace asio = boost::asio;
    using tcp = asio::ip::tcp;

    namespace
    {
        /**
         * The backend has no use for a body (the relay refuses every request that has one): a local process that connects
         * to it directly and sends one is cut off at this size.
         */
        constexpr std::size_t BACKEND_BODY_LIMIT = 1024;
        /**
         * Drogon's idle timer for the loopback connections: only a backstop. The relay owns every time limit of a client
         * connection and closes the backend connection with it, so this is far above any request (a request may wait for
         * the database), and it only bounds a local process that connects to the backend port and says nothing.
         */
        constexpr std::size_t BACKEND_IDLE_SECONDS = 600;
        /** The secret of the peer header: random bytes, hex encoded (256 bit). */
        constexpr std::size_t SECRET_BYTES = 32;
        /** The warning about a request without the secret is logged at most this often. */
        constexpr std::chrono::seconds BYPASS_LOG_INTERVAL{10};
        /** Time each of the last steps of the shutdown (the worker threads, the barrier in the I/O loop) gets at most. */
        constexpr std::chrono::milliseconds FINAL_PHASE_LIMIT{500};
        /** Time Drogon gets to start listening (it only has to create the listener and the event loops). */
        constexpr std::chrono::seconds HOST_START_LIMIT{10};

        /**
         * Drogon creates a directory tree for uploaded files below this path when it starts (256 directories, default
         * `./uploads/tmp`). The API takes no uploads, so the path is one that cannot be created: nothing lands on disk
         * (Drogon logs one error per directory, which HostLogFilter drops).
         */
#ifdef _WIN32
        constexpr const char *UNUSABLE_UPLOAD_PATH = "NUL\\dtserver-api";
#else
        constexpr const char *UNUSABLE_UPLOAD_PATH = "/dev/null/dtserver-api";
#endif

        std::string errorBody(std::string_view Message)
        {
            ApiJson Body = ApiJson::object();
            Body["error"] = std::string(Message);
            return Body.dump();
        }

        drogon::HttpResponsePtr toDrogon(ApiResponse Response, bool CloseConnection)
        {
            auto Result = drogon::HttpResponse::newHttpResponse();
            Result->setStatusCode(static_cast<drogon::HttpStatusCode>(Response.Status));
            if (Response.ContentType.empty())
                Result->setContentTypeCode(drogon::CT_NONE); // no Content-Type header (Drogon would add text/html)
            else
                Result->setContentTypeString(Response.ContentType);
            for (const auto &[Name, Value] : Response.Headers)
            {
                // the private header is set below and only for a static asset: no route may produce it by another way
                if (equalsIgnoreCase(Name, STATIC_HEADER))
                    throw std::logic_error("a response header of a route uses the private static asset header");
                Result->addHeader(Name, Value);
            }
            if (Response.isStatic())
            {
                // A static asset (HttpTypes.h): an EMPTY 200 that names the file; the relay (the only reader of this header)
                // answers with the real bytes. Nothing of the file is copied into Drogon.
                if (!Response.Body.empty() || Response.Status != 200)
                    throw std::logic_error("a static asset answer must be a 200 with an empty body");
                Result->addHeader(std::string(STATIC_HEADER), Response.StaticAsset);
            }
            Result->setBody(std::move(Response.Body));
            if (CloseConnection)
                Result->setCloseConnection(true);
            return Result;
        }

        drogon::HttpResponsePtr errorReply(int Status, std::string_view Message)
        {
            ApiResponse Response;
            Response.Status = Status;
            Response.ContentType = "application/json";
            Response.Body = errorBody(Message);
            return toDrogon(std::move(Response), true);
        }

        /** Drogon's log lines go to the log of the server (what is dropped, cut or escaped: HostLog.h). */
        HostLogFilter &hostLogFilter()
        {
            static HostLogFilter Filter;
            return Filter;
        }

        void logHostMessage(const char *Data, std::uint64_t Length)
        {
            const HostLogDecision Decision =
                hostLogFilter().classify(std::string_view(Data, static_cast<std::size_t>(Length)), std::chrono::steady_clock::now());
            switch (Decision.Level)
            {
            case HostLogLevel::Drop:
                return;
            case HostLogLevel::Error:
                DT_LOG_ERROR() << "HTTP server (Drogon): " << Decision.Text;
                return;
            case HostLogLevel::Warn:
                DT_LOG_WARN() << "HTTP server (Drogon): " << Decision.Text;
                return;
            case HostLogLevel::Debug:
                DT_LOG_DEBUG() << "HTTP server (Drogon): " << Decision.Text;
                return;
            }
        }

        /** Drogon is one application per process: it can be started once and not again after it was stopped. */
        std::atomic<bool> HostClaimed{false};

        /** The state of the host thread that start() waits for. */
        struct HostSignal
        {
            std::mutex Mutex;
            std::condition_variable Changed;
            bool Listening = false;
            bool Exited = false;
            std::uint16_t Port = 0;
            std::string Failure;
        };

        /** The code of a request that is answered here (not by the router): a JSON error and the connection closed. */
        enum class Refusal
        {
            None,
            Overloaded,
            Stopped
        };

        /** The answer of the host side that a job delivers (or drops when the host is gone). */
        using Reply = drogon::AdviceCallback;
    }

    /**
     * Everything the worker threads touch. It is owned by shared_ptr: the Impl, every worker thread and every queued job hold
     * one, so a worker that is stuck in the database driver and is abandoned (detached) never refers to a destroyed object.
     * Drogon's advices do NOT hold it: they reach it through a Slot that shutdown() empties, so the router, the
     * authenticator and the throttle are destroyed with the ApiService and not (as statics of Drogon) after
     * `curl_global_cleanup`. The event loops of Drogon are not part of it either: a worker delivers its answer under `Mutex`
     * and only while its callback is still there; shutdown() takes the callbacks of the requests that did not end and lets
     * the loop destroy them.
     */
    struct ApiService::Core
    {
        Core(std::shared_ptr<HistoryDatabase> Db, std::optional<BasicAuth> Auth, std::string PeerSecret, std::size_t QueueLimit,
             std::chrono::milliseconds AbandonTime)
            : Database(Db), Router(std::move(Db), std::move(Auth)), Secret(std::move(PeerSecret)), MaxQueued(QueueLimit),
              AbandonAfter(AbandonTime)
        {
        }

        std::shared_ptr<HistoryDatabase> Database;
        ApiRouter Router;
        /** The token that the relay puts into the peer header of every request (never logged; wiped at shutdown). */
        std::string Secret;
        const std::size_t MaxQueued;
        /**
         * A job that starts later than this after its request arrived is abandoned: the relay's deadline for the answer head
         * (`BackendResponseTimeout`) began BEFORE the request arrived here, so the relay has answered 504 and closed the
         * connection by then (see handleJob()).
         */
        const std::chrono::milliseconds AbandonAfter;

        /** Overwrites the secret (call only when no thread can read it any more: Drogon's I/O thread is joined). */
        void wipeSecret() { OPENSSL_cleanse(Secret.data(), Secret.size()); }

        std::atomic<bool> Stopping{false};
        /** Requests that came without the secret (a process that connected to the backend port directly). */
        std::atomic<std::uint64_t> BypassAttempts{0};
        std::atomic<std::uint64_t> RejectedOverloaded{0};
        /** Jobs the workers skipped because they started later than `AbandonAfter` after their request arrived. */
        std::atomic<std::uint64_t> SkippedAbandoned{0};
        /** Time of the last warning about a bypass, in milliseconds of the steady clock (0: none yet). */
        std::atomic<std::int64_t> LastBypassLogMs{0};

        std::mutex Mutex; // guards everything below
        std::condition_variable Changed;      // InFlight, ExitedWorkers or LoopBarrier changed
        std::condition_variable JobAvailable; // Jobs or PoolStopped changed
        std::deque<std::function<void()>> Jobs;
        std::size_t PeakQueued = 0;
        bool PoolStopped = false;
        std::size_t ExitedWorkers = 0;
        /** Requests that were handed to the pool and whose answer was not delivered yet. */
        std::size_t InFlight = 0;
        bool LoopBarrier = false;
        /** The connections of the requests in flight (so that shutdown() can close them when a request does not end). */
        struct PendingRequest
        {
            std::weak_ptr<trantor::TcpConnection> Connection;
            /** The way to answer; shutdown() takes the function out (it refers to the connection) for the loop to destroy. */
            std::shared_ptr<Reply> Callback;
        };
        std::map<std::uint64_t, PendingRequest> Pending;
        std::uint64_t NextId = 0;

        /** Queues a job for the worker threads. */
        Refusal submit(std::function<void(std::uint64_t)> Job, std::weak_ptr<trantor::TcpConnection> Connection,
                       std::shared_ptr<Reply> Callback)
        {
            {
                std::lock_guard Lock(Mutex);
                if (PoolStopped)
                    return Refusal::Stopped;
                if (Jobs.size() >= MaxQueued)
                    return Refusal::Overloaded;
                const std::uint64_t Id = NextId;
                // nothing is changed if one of the allocations throws
                Pending.emplace(Id, PendingRequest{std::move(Connection), std::move(Callback)});
                try
                {
                    Jobs.push_back([Job = std::move(Job), Id] { Job(Id); });
                }
                catch (...)
                {
                    Pending.erase(Id);
                    throw;
                }
                ++NextId;
                ++InFlight;
                PeakQueued = std::max(PeakQueued, Jobs.size());
            }
            JobAvailable.notify_one();
            return Refusal::None;
        }

        void workerLoop()
        {
            for (;;)
            {
                std::function<void()> Job;
                {
                    std::unique_lock Lock(Mutex);
                    JobAvailable.wait(Lock, [this] { return PoolStopped || !Jobs.empty(); });
                    if (PoolStopped)
                        return; // jobs that are still queued are dropped by shutdown()
                    Job = std::move(Jobs.front());
                    Jobs.pop_front();
                }
                Job();
            }
        }

        /**
         * Hands an answer to Drogon (it queues it in the loop of the connection), unless shutdown() took the callback. The
         * callback is called at most once (a second call finds it empty).
         */
        void deliver(const std::shared_ptr<Reply> &Callback, const drogon::HttpResponsePtr &Response)
        {
            std::lock_guard Lock(Mutex);
            if (!*Callback)
                return; // the shutdown closed the connection of this request
            try
            {
                (*Callback)(Response);
            }
            catch (...)
            {
                DT_LOG_WARN() << "the REST API could not hand an answer to the HTTP server";
            }
        }

        void jobFinished(std::uint64_t Id)
        {
            {
                std::lock_guard Lock(Mutex);
                --InFlight;
                Pending.erase(Id);
            }
            Changed.notify_all();
        }

        /** Runs on a worker thread: handles one request and delivers the answer. */
        void handleJob(std::uint64_t Id, const ApiRequest &Request, const asio::ip::address &Peer,
                       const std::shared_ptr<Reply> &Callback, std::chrono::steady_clock::time_point Arrival)
        {
            // A request that waited longer than `BackendResponseTimeout` for a worker has nobody to answer: the relay's deadline
            // for the answer head started before the request arrived here, so the relay has answered 504 and closed the
            // connection by now. The login check and the database query are skipped. (No look at the connection: its state
            // is written by Drogon's loop and cannot be read from a worker thread without a data race. The relay does not
            // watch the client during the wait, so a client that left is not noticed either: its answer is simply discarded.)
            if (std::chrono::steady_clock::now() - Arrival > AbandonAfter)
            {
                ++SkippedAbandoned;
                deliver(Callback, errorReply(503, "the request was abandoned"));
                jobFinished(Id);
                return;
            }
            ApiResponse Response;
            try
            {
                Response = Router.handle(Request, Peer);
            }
            catch (...)
            {
                DT_LOG_ERROR() << "unexpected error in the REST API";
                Response = errorResponse(ApiError::internal());
            }
            // (HEAD reaches the router as GET, Drogon sends no body for it and keeps the Content-Length of the GET)
            drogon::HttpResponsePtr Result;
            try
            {
                Result = toDrogon(std::move(Response), Stopping.load());
            }
            catch (...)
            {
                Result = errorReply(500, "internal error");
            }
            deliver(Callback, Result);
            jobFinished(Id);
        }

        /** The answer of a request that was not handed to a worker (called on the I/O thread). */
        static void answer(const std::shared_ptr<Reply> &Callback, const drogon::HttpResponsePtr &Response)
        {
            if (!*Callback)
                return;
            Reply Taken = std::move(*Callback);
            *Callback = nullptr; // a moved-from std::function is only "valid but unspecified"
            Taken(Response);
        }

        /**
         * Reads the private peer header (`<secret> <address>`): the address if the secret is the right one, else nullopt.
         * The comparison takes the same time whatever the guess (the secret is fixed length hex).
         */
        std::optional<std::string> peerFrom(const drogon::HttpRequest &Req) const
        {
            const std::string &Value = Req.getHeader("x-dt-peer");
            const std::size_t Space = Value.find(' ');
            if (Space == std::string::npos || Space != Secret.size())
                return std::nullopt;
            if (CRYPTO_memcmp(Value.data(), Secret.data(), Secret.size()) != 0)
                return std::nullopt;
            return Value.substr(Space + 1);
        }

        /** Counts a request without the secret and logs it, rarely, without any value of the request. */
        void noteBypass(const drogon::HttpRequest &Req)
        {
            ++BypassAttempts;
            const std::int64_t Now =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            std::int64_t Last = LastBypassLogMs.load();
            const std::int64_t Interval = std::chrono::duration_cast<std::chrono::milliseconds>(BYPASS_LOG_INTERVAL).count();
            if ((Last == 0 || Now - Last >= Interval) && LastBypassLogMs.compare_exchange_strong(Last, Now))
                DT_LOG_WARN() << "REST API: a request reached the internal HTTP port without the relay's secret and was refused "
                                 "(a local process connected to it directly) peer="
                              << Req.peerAddr().toIp();
        }

        /**
         * The first thing that happens to every request on the backend (I/O thread, Drogon's synchronous advice). The relay has
         * validated the head and carries the client address; this is the minimal defensive re-check. Returns the answer for a
         * request that is refused here, null for one that goes on to the router advice. `Self` is null after shutdown().
         */
        static drogon::HttpResponsePtr screen(const std::shared_ptr<Core> &Self, const drogon::HttpRequestPtr &Req)
        {
            try
            {
                if (!Self)
                    return errorReply(503, "the REST API is shutting down");
                if (!Self->peerFrom(*Req))
                {
                    Self->noteBypass(*Req);
                    return errorReply(403, "forbidden");
                }
                if (Self->Stopping.load())
                    return errorReply(503, "the REST API is shutting down");
                if (Req->bodyLength() != 0)
                    return errorReply(400, "the API is read-only: a request must not have a body");
                // Drogon answers `OPTIONS /*` itself (200 with an Allow list, no authentication, HttpServer.cc
                // onHttpRequest): the router answers it like any other target instead.
                if (Req->method() == drogon::Options && Req->path() == "/*")
                    Req->setPath("/options-asterisk");
                return nullptr;
            }
            catch (...)
            {
                DT_LOG_ERROR() << "unexpected error in the REST API";
                return errorReply(500, "internal error");
            }
        }

        /** The request advice (I/O thread): gives the request to a worker; the answer comes through `Callback`. */
        static void onRequest(const std::shared_ptr<Core> &Self, const drogon::HttpRequestPtr &Req, Reply &&Callback)
        {
            // The shared state exists before anything can throw: whatever happens, the request is answered through it, once.
            auto Shared = std::make_shared<Reply>(std::move(Callback));
            Callback = nullptr;
            bool Handed = false;
            try
            {
                ApiRequest Request;
                Request.Method = Req->methodString();
                Request.Target = Req->getOriginalPath();
                if (!Req->query().empty())
                {
                    Request.Target += '?';
                    Request.Target += Req->query();
                }
                for (const auto &[Name, Value] : Req->headers())
                    if (Name != "x-dt-peer" && !equalsIgnoreCase(Name, STATIC_HEADER)) // the router never sees the private headers
                        Request.Headers.emplace_back(Name, Value);
                // the address of the client, as the relay saw it (screen() has checked the secret)
                const std::optional<std::string> PeerText = Self->peerFrom(*Req);
                boost::system::error_code Ec;
                const asio::ip::address Peer = asio::ip::make_address(PeerText.value_or(std::string()), Ec);
                const asio::ip::address Address = Ec ? asio::ip::address(asio::ip::address_v4::any()) : Peer;
                const std::shared_ptr<trantor::TcpConnection> Connection = Req->getConnectionPtr().lock();
                const auto Arrival = std::chrono::steady_clock::now();
                // the callback is shared between the job and this function: if the pool refuses, the answer is made here
                const Refusal Result = Self->submit(
                    [Self, Request = std::move(Request), Address, Shared, Arrival](std::uint64_t Id) mutable {
                        Self->handleJob(Id, Request, Address, Shared, Arrival);
                    },
                    Connection, Shared);
                if (Result == Refusal::None)
                {
                    Handed = true;
                    return;
                }
                if (Result == Refusal::Overloaded)
                {
                    ++Self->RejectedOverloaded;
                    answer(Shared, errorReply(503, "the REST API is overloaded"));
                }
                else
                    answer(Shared, errorReply(503, "the REST API is shutting down"));
            }
            catch (...)
            {
                DT_LOG_ERROR() << "unexpected error in the REST API";
                if (Handed)
                    return; // the job owns the answer now
                try
                {
                    answer(Shared, errorReply(500, "internal error"));
                }
                catch (...)
                {
                }
            }
        }
    };

    /**
     * What Drogon's advices hold instead of the Core: the Core as long as the service runs, nothing after shutdown() (the
     * advices then answer 503 themselves). Drogon keeps its advices until the process ends.
     */
    struct ApiService::Slot
    {
        std::mutex Mutex;
        std::shared_ptr<Core> Value;

        std::shared_ptr<Core> get()
        {
            std::lock_guard Lock(Mutex);
            return Value;
        }

        void reset()
        {
            std::shared_ptr<Core> Old;
            {
                std::lock_guard Lock(Mutex);
                Old.swap(Value);
            }
            // `Old` is released outside the lock
        }
    };

    namespace
    {
        /**
         * Waits until something accepts a connection on the loopback port of the HTTP server, at most until `Deadline`.
         * Drogon runs the beginning advices BEFORE it starts to listen and the listener starts on another thread, so "the host
         * is running" does not yet mean "the port accepts connections".
         */
        bool probeAccepts(std::uint16_t Port, std::chrono::steady_clock::time_point Deadline)
        {
            while (std::chrono::steady_clock::now() < Deadline)
            {
                asio::io_context Io;
                tcp::socket Socket(Io);
                bool Connected = false;
                Socket.async_connect(tcp::endpoint(asio::ip::address_v4::loopback(), Port),
                                     [&](const boost::system::error_code &Ec) { Connected = !Ec; });
                Io.run_for(std::chrono::milliseconds(250));
                boost::system::error_code Ignored;
                Socket.close(Ignored);
                if (Connected)
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false;
        }

        std::string randomSecret()
        {
            std::array<unsigned char, SECRET_BYTES> Bytes{};
            if (RAND_bytes(Bytes.data(), static_cast<int>(Bytes.size())) != 1)
                throw ApiStartError(ApiStartError::Kind::Transport, "cannot create the secret of the REST API (no random numbers)");
            static const char *Digits = "0123456789abcdef";
            std::string Hex;
            Hex.reserve(Bytes.size() * 2);
            for (const unsigned char Byte : Bytes)
            {
                Hex += Digits[Byte >> 4];
                Hex += Digits[Byte & 15];
            }
            return Hex;
        }
    }

    struct ApiService::Impl
    {
        std::unique_ptr<Relay> TheRelay;
        std::shared_ptr<Core> C;
        std::shared_ptr<Slot> TheSlot = std::make_shared<Slot>();
        std::chrono::milliseconds ShutdownGrace;
        std::size_t WorkerCount;
        /** The loopback port of Drogon. */
        std::uint16_t BackendPort = 0;

        struct Worker
        {
            std::thread Thread;
            std::shared_ptr<std::atomic<bool>> Finished = std::make_shared<std::atomic<bool>>(false);
        };

        std::thread HostThread;
        std::shared_ptr<HostSignal> Signal = std::make_shared<HostSignal>();
        std::vector<Worker> Workers;
        std::atomic<bool> ShutDown{false};
        /** A thread was detached (a worker stuck in a query, or the Drogon thread that never started): the process must end with quick_exit. */
        std::atomic<bool> Abandoned{false};
        /** The Drogon thread was detached (it could still read the secret). */
        bool HostDetached = false;

        Impl(const ApiServiceOptions &Options, std::unique_ptr<Relay> Front, std::shared_ptr<HistoryDatabase> Db,
             std::optional<BasicAuth> Auth, std::string Secret)
            : TheRelay(std::move(Front)),
              ShutdownGrace(Options.ShutdownGrace),
              WorkerCount(Options.WorkerThreads == 0 ? 1 : Options.WorkerThreads)
        {
            C = std::make_shared<Core>(std::move(Db), std::move(Auth), std::move(Secret),
                                       std::max<std::size_t>(Options.MaxQueuedRequests, 1), Options.BackendResponseTimeout);
            TheSlot->Value = C;
        }

        ~Impl()
        {
            // a start that failed (start() has already shut down what it started; this is the net below it): joinable
            // threads must never be destroyed, that would end the process
            if (!ShutDown.load())
            {
                try
                {
                    shutdown();
                }
                catch (...)
                {
                    DT_LOG_ERROR() << "the REST API could not be shut down after a failed start";
                }
            }
        }

        /** Starts Drogon on its own thread, on a loopback port of its own; returns when it listens. Called at most once per process. */
        void startHost()
        {
            static std::once_flag LogHooked;
            std::call_once(LogHooked, [] {
                trantor::Logger::setOutputFunction([](const char *Data, const std::uint64_t Length) { logHostMessage(Data, Length); },
                                                   [] {});
            });
            trantor::Logger::setLogLevel(trantor::Logger::kWarn);

            auto &App = drogon::app();
            App.addListener("127.0.0.1", 0); // the backend: loopback, a port the system picks (it cannot collide)
            App.setThreadNum(1);          // one I/O thread; the work is done by the pool
            App.disableSigtermHandling(); // SIGINT and SIGTERM belong to ServerApp (ShutdownSignals)
            App.disableSession();
            App.setUploadPath(UNUSABLE_UPLOAD_PATH);
            App.setFileTypes({}); // no static files
            App.enableGzip(false);
            App.enableBrotli(false);
            App.setGzipStatic(false);
            App.setBrStatic(false);
            App.enableServerHeader(false);
            App.enableDateHeader(false); // like the former Beast implementation (no `Date` header)
            // The relay owns every time limit; Drogon's idle timer is a backstop for a local process that connects directly.
            App.setIdleConnectionTimeout(BACKEND_IDLE_SECONDS);
            App.setClientMaxBodySize(BACKEND_BODY_LIMIT);
            App.setClientMaxMemoryBodySize(BACKEND_BODY_LIMIT);

            // The advices reach the Core through the slot, which shutdown() empties (Drogon keeps its advices until the
            // process ends and must not keep the router, the authenticator and the throttle alive).
            std::shared_ptr<Slot> TheSlotCopy = TheSlot;
            App.registerSyncAdvice([TheSlotCopy](const drogon::HttpRequestPtr &Req) { return Core::screen(TheSlotCopy->get(), Req); });
            App.registerPreRoutingAdvice([TheSlotCopy](const drogon::HttpRequestPtr &Req, drogon::AdviceCallback &&Callback,
                                                       drogon::AdviceChainCallback &&) {
                if (const auto Self = TheSlotCopy->get())
                    Core::onRequest(Self, Req, std::move(Callback));
                else
                    Callback(errorReply(503, "the REST API is shutting down"));
            });
            std::shared_ptr<HostSignal> Sig = Signal;
            App.registerBeginningAdvice([Sig] {
                std::lock_guard Lock(Sig->Mutex);
                const auto Listeners = drogon::app().getListeners();
                if (Listeners.empty())
                    Sig->Failure = "the HTTP server has no listener";
                else
                    Sig->Port = Listeners.front().toPort();
                Sig->Listening = true;
                Sig->Changed.notify_all();
            });

            const auto StartDeadline = std::chrono::steady_clock::now() + HOST_START_LIMIT;
            HostThread = std::thread([Sig] {
                try
                {
                    drogon::app().run(); // returns after quit()
                }
                catch (const std::exception &E)
                {
                    std::lock_guard Lock(Sig->Mutex);
                    Sig->Failure = E.what();
                }
                catch (...)
                {
                    std::lock_guard Lock(Sig->Mutex);
                    Sig->Failure = "unknown error";
                }
                {
                    std::lock_guard Lock(Sig->Mutex);
                    Sig->Exited = true;
                }
                Sig->Changed.notify_all();
            });

            bool Ok;
            {
                std::unique_lock Lock(Signal->Mutex);
                Signal->Changed.wait_until(Lock, StartDeadline, [this] { return Signal->Listening || Signal->Exited; });
                Ok = Signal->Listening && Signal->Failure.empty();
            }
            std::string Reason;
            if (Ok)
            {
                // The beginning advice runs before Drogon starts to listen: wait until the port accepts a connection.
                {
                    std::lock_guard Lock(Signal->Mutex);
                    BackendPort = Signal->Port;
                }
                Ok = BackendPort != 0 && probeAccepts(BackendPort, StartDeadline);
                if (!Ok)
                    Reason = "the HTTP server did not accept connections within " + std::to_string(HOST_START_LIMIT.count()) + " seconds";
            }
            if (!Ok)
            {
                if (Reason.empty())
                {
                    std::lock_guard Lock(Signal->Mutex);
                    Reason = Signal->Failure.empty() ? "the HTTP server did not start" : Signal->Failure;
                }
                stopHost();
                throw ApiStartError(ApiStartError::Kind::Transport, "cannot start the HTTP server of the REST API: " + Reason);
            }
        }

        /**
         * Stops Drogon and waits for its thread. Drogon cannot be started again afterwards. If the thread never reached its
         * loop (so quit() cannot be called) it is detached and reported through `Abandoned`, not waited for.
         */
        void stopHost()
        {
            if (!HostThread.joinable())
                return;
            bool CanJoin = true;
            {
                std::unique_lock Lock(Signal->Mutex);
                if (Signal->Listening)
                {
                    Lock.unlock();
                    drogon::app().quit();
                }
                else if (!Signal->Exited)
                {
                    // run() has not reached the main loop: wait a moment, quit() must not be called before it
                    Signal->Changed.wait_for(Lock, std::chrono::seconds(2), [this] { return Signal->Listening || Signal->Exited; });
                    if (Signal->Listening)
                    {
                        Lock.unlock();
                        drogon::app().quit();
                    }
                    else if (!Signal->Exited)
                        CanJoin = false;
                }
            }
            if (CanJoin)
                HostThread.join();
            else
            {
                DT_LOG_WARN() << "the HTTP server of the REST API did not reach its event loop: its thread is abandoned";
                Abandoned = true;
                HostDetached = true;
                HostThread.detach(); // it holds only the shared HostSignal
            }
        }

        /** Starts the worker threads; if one cannot be created the ones started so far stay in `Workers` (shutdown() ends them). */
        void startWorkers()
        {
            Workers.reserve(WorkerCount);
            for (std::size_t Started = 0; Started < WorkerCount; ++Started)
            {
                Workers.emplace_back();
                Worker &W = Workers.back();
                try
                {
                    W.Thread = std::thread([Core = C, Finished = W.Finished] {
                        try
                        {
                            Core->workerLoop();
                        }
                        catch (...)
                        {
                            DT_LOG_ERROR() << "a worker thread of the REST API ended by an exception";
                        }
                        Finished->store(true);
                        {
                            std::lock_guard Lock(Core->Mutex);
                            ++Core->ExitedWorkers;
                        }
                        Core->Changed.notify_all();
                    });
                }
                catch (...)
                {
                    Workers.pop_back(); // no thread: it must not be waited for
                    throw;
                }
            }
        }

        void shutdown()
        {
            if (ShutDown.exchange(true))
                return;
            const auto GraceEnd = std::chrono::steady_clock::now() + ShutdownGrace;
            // Stop listening FIRST: a client that connects now is refused (as before the HTTP server library was used). The
            // idle connections are closed; the requests that are being served finish within the grace period.
            TheRelay->stopAccepting();
            bool Done = TheRelay->waitIdle(GraceEnd);
            {
                std::unique_lock Lock(C->Mutex);
                Done = C->Changed.wait_until(Lock, GraceEnd, [this] { return C->InFlight == 0; }) && Done;
            }
            // From now on a request that still reaches the HTTP server is answered 503 (and its connection closed).
            C->Stopping = true;
            bool Complete = Done;
            if (!Done)
                DT_LOG_WARN() << "the REST API did not stop within " << ShutdownGrace.count() / 1000 << " seconds";
            // Every client connection ends now (and with it its connection to the HTTP server): a request that did not end
            // is abandoned. The relay thread only does non-blocking I/O, so this is quick.
            TheRelay->stop();
            // The last steps are bounded: a worker can be stuck in the database driver (a host that vanished without a
            // reset). Such a worker is abandoned, not waited for.
            const auto FinalEnd = std::chrono::steady_clock::now() + std::min(ShutdownGrace, FINAL_PHASE_LIMIT);
            std::deque<std::function<void()>> Dropped;
            {
                std::unique_lock Lock(C->Mutex);
                C->PoolStopped = true;
                Dropped.swap(C->Jobs); // jobs that were not started: destroyed below, while Drogon still runs
                C->JobAvailable.notify_all();
                const bool Exited = C->Changed.wait_until(Lock, FinalEnd, [this] { return C->ExitedWorkers == Workers.size(); });
                Complete = Complete && Exited;
            }
            Dropped.clear();
            if (Done && !Complete)
                DT_LOG_WARN() << "the REST API did not stop within " << ShutdownGrace.count() / 1000 << " seconds";
            // A request that did not end (a stuck worker) keeps its connection open: its callback refers to the connection.
            // Close those connections now and let the loop destroy the callbacks (a worker that comes back later finds
            // none). The answers that were just delivered are queued in the loop as well: it does everything before
            // Drogon is stopped (the task queued last runs after them).
            {
                std::vector<std::shared_ptr<trantor::TcpConnection>> Stuck;
                auto Taken = std::make_shared<std::vector<Reply>>();
                {
                    std::lock_guard Lock(C->Mutex);
                    for (auto &[Id, Request] : C->Pending)
                    {
                        if (auto Strong = Request.Connection.lock())
                            Stuck.push_back(std::move(Strong));
                        if (Request.Callback && *Request.Callback)
                        {
                            Taken->push_back(std::move(*Request.Callback));
                            *Request.Callback = nullptr; // a moved-from std::function is only "valid but unspecified"
                        }
                    }
                }
                bool HostRunning;
                {
                    std::lock_guard Lock(Signal->Mutex);
                    HostRunning = Signal->Listening && !Signal->Exited;
                }
                if (auto *Loop = HostRunning ? drogon::app().getIOLoop(0) : nullptr)
                {
                    for (const auto &Connection : Stuck)
                        Connection->forceClose();
                    Stuck.clear();
                    {
                        std::lock_guard Lock(C->Mutex);
                        C->LoopBarrier = false;
                    }
                    Loop->queueInLoop([Core = C, Taken]() mutable {
                        Taken->clear(); // the connections of the stuck requests go with their callbacks
                        {
                            std::lock_guard Lock(Core->Mutex);
                            Core->LoopBarrier = true;
                        }
                        Core->Changed.notify_all();
                    });
                    Taken.reset();
                    std::unique_lock Lock(C->Mutex);
                    C->Changed.wait_for(Lock, FINAL_PHASE_LIMIT, [this] { return C->LoopBarrier; });
                }
            }
            stopHost();
            // Drogon is stopped: the advices find an empty slot from now on (and answer 503 if one is still called), and the
            // Core (router, authenticator, throttle) belongs to this service and its workers alone.
            TheSlot->reset();
            if (!HostDetached)
                C->wipeSecret(); // nobody reads it any more (Drogon's thread is joined); the relay wiped its own copy in stop()
            for (Worker &W : Workers)
            {
                if (!W.Thread.joinable())
                    continue;
                if (W.Finished->load())
                    W.Thread.join();
                else
                {
                    Abandoned = true;
                    W.Thread.detach(); // stuck in a query; it only holds shared state (the Core and the database)
                }
            }
            C->Database->close();
        }
    };

    std::optional<tcp::endpoint> ApiService::parseListen(const std::string &ListenText)
    {
        // `ip:port` or `[v6]:port` (the port is a number up to 65535)
        std::string_view S = Text::trim(ListenText); // like Rust's str::trim: any Unicode white space
        std::string_view Host, Port;
        if (!S.empty() && S.front() == '[')
        {
            const std::size_t Close = S.find(']');
            if (Close == std::string_view::npos || Close + 1 >= S.size() || S[Close + 1] != ':')
                return std::nullopt;
            Host = S.substr(1, Close - 1);
            Port = S.substr(Close + 2);
        }
        else
        {
            const std::size_t Colon = S.rfind(':');
            if (Colon == std::string_view::npos || S.find(':') != Colon)
                return std::nullopt;
            Host = S.substr(0, Colon);
            Port = S.substr(Colon + 1);
        }
        if (Port.empty() || Port.size() > 5)
            return std::nullopt;
        unsigned PortNumber = 0;
        for (const char C : Port)
        {
            if (C < '0' || C > '9')
                return std::nullopt;
            PortNumber = PortNumber * 10 + static_cast<unsigned>(C - '0');
        }
        if (PortNumber > 65535)
            return std::nullopt;
        const bool Bracketed = !S.empty() && S.front() == '[';
        // the host has to be an address of the right family (no host names)
        boost::system::error_code Ec;
        const auto Address = asio::ip::make_address(std::string(Host), Ec);
        if (Ec || Host.find('%') != std::string_view::npos || (Bracketed != Address.is_v6()))
            return std::nullopt;
        if (!Bracketed)
        {
            // a plain IPv4 address has to be dotted-decimal (inet_pton may accept less on other platforms)
            std::size_t Dots = 0;
            for (const char C : Host)
                Dots += C == '.' ? 1 : 0;
            if (Dots != 3)
                return std::nullopt;
        }
        return tcp::endpoint(Address, static_cast<std::uint16_t>(PortNumber));
    }

    std::unique_ptr<ApiService> ApiService::start(ApiServiceOptions Options)
    {
        const auto Endpoint = parseListen(Options.Listen);
        if (!Endpoint)
            throw ApiStartError(ApiStartError::Kind::InvalidListen,
                                "run.api.listen " + debugString(Options.Listen) +
                                    " is not a socket address (expected host:port, for example 127.0.0.1:8080)");
        auto Database = HistoryDatabase::create(Options.DatabaseUrl, Options.SearchPath);
        std::optional<BasicAuth> Auth;
        if (Options.Authenticator)
        {
            auto Throttle = Options.Throttle ? Options.Throttle : LoginThrottle::create(ThrottleConfig{});
            Auth.emplace(Options.Authenticator, std::move(Throttle), Options.BehindProxy);
        }
        std::string Secret = randomSecret();
        // OUR listener first: a taken port is a clean error here, before Drogon (which would end the process) is involved,
        // and before the one start of Drogon per process is claimed
        RelayOptions Front;
        Front.Listen = *Endpoint;
        Front.Secret = Secret;
        Front.BehindProxy = Options.BehindProxy;
        Front.MaxConnections = Options.MaxConnections;
        Front.MaxConnectionsPerIp = Options.MaxConnectionsPerIp.value_or(std::max<std::size_t>(Options.MaxConnections / 4, 1));
        Front.RequestTimeout = Options.RequestTimeout;
        Front.IdleTimeout = Options.IdleTimeout;
        Front.WriteTimeout = Options.WriteTimeout;
        Front.WriteStallTimeout = Options.WriteStallTimeout;
        Front.ClientSendBufferForTests = Options.ClientSendBufferForTests;
        Front.ClosingLinger = Options.ClosingLinger;
        Front.BackendResponseTimeout = Options.BackendResponseTimeout;
        Front.BackendPoolSize = std::min<std::size_t>(Options.MaxConnections, Options.BackendPoolSize);
        Front.MaxWaitingRequests = Options.MaxWaitingBackendRequests.value_or(Options.MaxQueuedRequests);
        Front.MaxBodyCopies = Options.MaxBodyCopies;
        Front.MaxBodyCopiesPerIp = Options.MaxBodyCopiesPerIp;
        auto TheRelay = Relay::bind(std::move(Front));
        // Drogon can be started once per process: a second start (also after the first service was shut down) fails
        if (HostClaimed.exchange(true))
            throw ApiStartError(ApiStartError::Kind::AlreadyStarted,
                                "the REST API can be started only once per process (the HTTP server library cannot be "
                                "restarted after it was stopped)");
        auto I = std::make_unique<Impl>(Options, std::move(TheRelay), std::move(Database), std::move(Auth), std::move(Secret));
        // Everything from here on can fail (a thread that cannot be created, an allocation): a failure runs the normal shutdown
        // (no joinable std::thread is ever destroyed: that would end the process) and surfaces as an ApiStartError.
        const auto Hook = [&](std::string_view Stage) {
            if (Options.StartHookForTests)
                Options.StartHookForTests(Stage);
        };
        try
        {
            I->startHost();
            Hook("host-started");
            I->startWorkers();
            Hook("workers-started");
            Hook("relay-starting");
            I->TheRelay->start(I->BackendPort);
        }
        catch (const ApiStartError &)
        {
            I->shutdown();
            throw;
        }
        catch (const std::exception &Error)
        {
            I->shutdown();
            throw ApiStartError(ApiStartError::Kind::Transport, std::string("cannot start the REST API: ") + Error.what());
        }
        catch (...)
        {
            I->shutdown();
            throw ApiStartError(ApiStartError::Kind::Transport, "cannot start the REST API");
        }
        return std::unique_ptr<ApiService>(new ApiService(std::move(I)));
    }

    ApiService::ApiService(std::unique_ptr<Impl> I) : I(std::move(I))
    {
    }

    ApiService::~ApiService()
    {
        shutdown();
    }

    tcp::endpoint ApiService::localEndpoint() const
    {
        return I->TheRelay->localEndpoint();
    }

    std::uint16_t ApiService::backendPortForTests() const
    {
        return I->BackendPort;
    }

    void ApiService::shutdown()
    {
        I->shutdown();
    }

    ApiServiceCounters ApiService::counters() const
    {
        ApiServiceCounters Result;
        const RelayCounters &R = I->TheRelay->counters();
        Result.ConnectionsAccepted = R.Accepted.load();
        Result.ConnectionsOpen = R.Open.load();
        Result.RefusedConnectionLimit = R.RefusedConnectionLimit.load();
        Result.RefusedPerIpLimit = R.RefusedPerIpLimit.load();
        Result.ClosedRequestTimeout = R.ClosedRequestTimeout.load();
        Result.ClosedIdle = R.ClosedIdle.load();
        Result.ClosedWriteTimeout = R.ClosedWriteTimeout.load();
        Result.ClosedWriteStall = R.ClosedWriteStall.load();
        Result.StaticServed = R.StaticServed.load();
        Result.StaticBytes = R.StaticBytes.load();
        Result.ClosedLingering = R.ClosedLingering.load();
        Result.RejectedMalformed = R.RejectedMalformed.load();
        Result.RejectedTooLarge = R.RejectedTooLarge.load();
        Result.RejectedFraming = R.RejectedFraming.load();
        Result.RejectedMethod = R.RejectedMethod.load();
        Result.RejectedBackend = R.RejectedBackend.load();
        Result.BackendFailures = R.BackendFailures.load();
        Result.BadGateways = R.BadGateways.load();
        Result.BackendTimeouts = R.BackendTimeouts.load();
        Result.RejectedWaitQueue = R.RejectedWaitQueue.load();
        Result.BackendConnectionsOpened = R.BackendConnectionsOpened.load();
        Result.BackendConnectionsDiscarded = R.BackendConnectionsDiscarded.load();
        Result.BackendConnectionsOpen = R.BackendOpen.load();
        Result.BackendConnectionsOpenPeak = R.BackendOpenPeak.load();
        Result.BackendBodyCopy = R.BackendBodyCopy.load();
        Result.BackendBodyCopyRefused = R.BackendBodyCopyRefused.load();
        Result.BackendBodyCopyAddresses = R.BackendBodyCopyAddresses.load();
        Result.BackendLimited = R.BackendLimited.load();
        Result.BackendIdle = R.BackendIdle.load();
        Result.BackendWaiting = R.BackendWaiting.load();
        Result.BackendWaited = R.BackendWaited.load();
        Result.JobsSkippedAbandoned = I->C->SkippedAbandoned.load();
        Result.Forwarded = R.Forwarded.load();
        Result.RequestsInProgress = R.Busy.load();
        Result.PeakBufferedBytes = R.PeakBufferedBytes.load();
        Result.BypassAttempts = I->C->BypassAttempts.load();
        Result.RejectedOverloaded = I->C->RejectedOverloaded.load();
        std::lock_guard Lock(I->C->Mutex);
        Result.Queued = I->C->Jobs.size();
        Result.PeakQueued = I->C->PeakQueued;
        Result.InFlight = I->C->InFlight;
        return Result;
    }

    bool ApiService::abandonedThreads() const
    {
        return I->Abandoned.load();
    }
}
