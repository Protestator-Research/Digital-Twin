#include "Server/ServerApp.h"

#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>

#include <curl/curl.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "Auth/SysmlAuthenticator.h"
#include "Broker/PgSessionStore.h"
#include "Broker/Tls.h"
#include "Logging/Log.h"
#include "Logging/Redact.h"
#include "Logging/Text.h"
#include "Twin/FacadeBackend.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        std::int64_t unixNowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count();
        }

        StoreSettings storeSettings(const HistoryConfig &History)
        {
            StoreSettings Settings;
            Settings.DatabaseUrl = History.DatabaseUrl;
            Settings.RetentionDays = History.RetentionDays;
            Settings.CheckpointIntervalSeconds = History.CheckpointIntervalSeconds;
            Settings.QueueCapacity = History.QueueCapacity;
            Settings.BatchSize = History.BatchSize;
            Settings.FlushIntervalMs = History.FlushIntervalMs;
            return Settings;
        }
    }

    ServerApp::~ServerApp()
    {
        try
        {
            shutdown();
        }
        catch (...)
        {
        }
    }

    void ServerApp::fail(const std::string &Message)
    {
        DT_LOG_ERROR() << Message;
        try
        {
            // what already runs is stopped, in the order of main.rs (broker, twin service, API, history store)
            ShutDown = true;
            stopAll();
        }
        catch (...)
        {
        }
        throw ServerStartError(Message, Abandoned);
    }

    std::unique_ptr<ServerApp> ServerApp::start(const Config &Configuration, std::shared_ptr<TwinBackend> Backend)
    {
        std::unique_ptr<ServerApp> App(new ServerApp());
        try
        {
            App->startInternal(Configuration, std::move(Backend));
        }
        catch (const ServerStartError &)
        {
            throw;
        }
        catch (const std::exception &Error)
        {
            App->fail(std::string("the server could not start: ") + Error.what());
        }
        return App;
    }

    std::unique_ptr<ServerApp> ServerApp::startFromArgs(const std::vector<std::string> &Args,
                                                        std::shared_ptr<TwinBackend> Backend, const EnvLookup &Env)
    {
        Config Configuration;
        try
        {
            Configuration = Config::fromArgs(Args, Env);
        }
        catch (const std::exception &Error)
        {
            DT_LOG_ERROR() << Error.what();
            throw ServerStartError(Error.what());
        }
        // the description of the configuration redacts passwords, the application key and database URLs
        DT_LOG_INFO() << "configuration loaded: " << Configuration.describe();
        return start(Configuration, std::move(Backend));
    }

    std::shared_ptr<Authenticator> ServerApp::makeAuthenticator(const Config &Configuration)
    {
        switch (Configuration.Mqtt.Authentication)
        {
        case AuthMode::None:
            DT_LOG_WARN() << "MQTT authentication is disabled (run.mqtt.authentication = \"none\"): every client is accepted";
            return nullptr;
        case AuthMode::Sysml:
            break;
        }
        if (Text::trim(Configuration.Sysml.Url).empty())
            fail("MQTT authentication needs the SysML backend: sysml.url is empty (or set run.mqtt.authentication to "
                 "\"none\")");
        std::shared_ptr<SysmlAuthenticator> Auth;
        try
        {
            Auth = SysmlAuthenticator::forAddress(Configuration.Sysml.Url, Configuration.Sysml.Port,
                                                  Configuration.Mqtt.sysmlAuthOptions());
        }
        catch (const std::exception &Error)
        {
            fail(std::string("cannot set up the MQTT authentication: ") + Error.what());
        }
        if (Configuration.Sysml.Url.find("://") != std::string::npos && Configuration.Sysml.Port != 80 &&
            Configuration.Sysml.Port != 443)
        {
            DT_LOG_WARN() << "sysml.url contains a scheme, so sysml.port is ignored for the login URL port="
                          << Configuration.Sysml.Port;
        }
        DT_LOG_INFO() << "MQTT clients are authenticated against the SysML backend login_url=" << redactUrl(Auth->url());
        return Auth;
    }

    void ServerApp::startBroker(const Config &Configuration, std::shared_ptr<Authenticator> Auth,
                                std::shared_ptr<LoginThrottle> Throttle, std::optional<BrokerTls> Tls)
    {
        BrokerOptions Options;
        Options.Tls = std::move(Tls);
        Options.Limits = Configuration.Mqtt.Limits;
        Options.Protocol = Configuration.Mqtt.Protocol;
        Options.Auth = std::move(Auth);
        Options.Throttle = Configuration.Mqtt.AuthThrottle;
        Options.SharedThrottle = std::move(Throttle); // the one of the REST API (same failure budget); null: the broker's own

        const std::string &SessionUrl = Configuration.Mqtt.SessionDatabaseUrl;
        std::unique_ptr<PgSessionStore> Store;
        if (Configuration.Mqtt.Limits.SessionExpiryMaxSeconds == 0)
        {
            // no session can outlive its connection, so there is nothing to store: the store is not even opened
            DT_LOG_INFO() << "MQTT session persistence is off because run.mqtt.limits.session_expiry_max_s is 0: every "
                             "session ends with its connection";
        }
        else if (SessionUrl.empty())
        {
            DT_LOG_WARN() << "MQTT sessions are kept in memory only and are lost when the server restarts: set "
                             "run.mqtt.session_database_url (environment variable DT_MQTT_SESSION_DATABASE_URL) to keep "
                             "them in PostgreSQL";
        }
        else
        {
            DT_LOG_INFO() << "MQTT sessions are stored in PostgreSQL (the URL is not logged)";
        }

        const std::string Port = std::to_string(Configuration.Mqtt.Port);
        std::shared_ptr<SessionStore> OpenedStore;
        try
        {
            if (Configuration.Mqtt.Limits.SessionExpiryMaxSeconds != 0 && !SessionUrl.empty())
            {
                SessionDatabase Database;
                Database.Url = SessionUrl;
                PgSessionStore::Opened Opened;
                try
                {
                    Opened = PgSessionStore::connect(Database, Configuration.Mqtt.Limits, unixNowMs());
                }
                catch (const std::exception &Error)
                {
                    // as in broker/mod.rs: the store error is wrapped
                    throw std::runtime_error(std::string("cannot open the MQTT session database: ") + Error.what());
                }
                DT_LOG_INFO() << "MQTT sessions loaded from the database sessions=" << Opened.Sessions.size();
                Store = std::move(Opened.Store);
                Options.Initial = std::move(Opened.Sessions);
                Options.Store = std::shared_ptr<SessionStore>(std::move(Store));
                // Options is moved into Broker::start: this copy is what a failed start has to close and ask
                OpenedStore = Options.Store;
            }
            TheBroker = Broker::start(Configuration.Mqtt.Port, std::move(Options));
        }
        catch (const std::exception &Error)
        {
            // a store that was opened before the listener failed is closed again
            if (OpenedStore)
            {
                try
                {
                    OpenedStore->shutdown(std::chrono::seconds(5));
                    Abandoned = Abandoned || OpenedStore->abandonedThreads();
                }
                catch (...)
                {
                }
            }
            // a setup thread that connect() let go after its time limit may still be inside libpq
            Abandoned = Abandoned || PgSessionStore::setupThreadAbandoned();
            fail("cannot start MQTT broker on port " + Port + ": " + Error.what());
        }
    }

    void ServerApp::startApi(const Config &Configuration, std::shared_ptr<Authenticator> Auth,
                             std::shared_ptr<LoginThrottle> Throttle)
    {
        if (Text::trim(Configuration.Api.Listen).empty())
        {
            DT_LOG_INFO() << "the REST API is disabled (no run.api.listen or DT_API_LISTEN)";
            return;
        }
        const std::string &DatabaseUrl = Configuration.Api.effectiveDatabaseUrl(Configuration.History);
        if (DatabaseUrl.empty())
            fail("the REST API needs a database: set run.api.database_url or run.history.database_url (or "
                 "DT_API_DATABASE_URL / DT_HISTORY_DATABASE_URL), or clear run.api.listen");
        // The same credentials and the same failure counting as the MQTT clients, when MQTT authentication is on.
        const bool Authenticated = Auth != nullptr;
        ApiServiceOptions Options;
        Options.Listen = Configuration.Api.Listen;
        Options.DatabaseUrl = DatabaseUrl;
        Options.BehindProxy = Configuration.Api.BehindProxy;
        if (Authenticated)
        {
            Options.Authenticator = std::move(Auth);
            Options.Throttle = std::move(Throttle);
        }
        if (Configuration.Api.BehindProxy)
            DT_LOG_INFO() << "REST API: the client address is taken from the last X-Forwarded-For entry "
                             "(run.api.behind_proxy)";
        try
        {
            Api = ApiService::start(std::move(Options));
        }
        catch (const std::exception &Error)
        {
            fail(std::string("cannot start the REST API: ") + Error.what());
        }
        std::ostringstream Address;
        Address << Api->localEndpoint();
        if (Authenticated)
            DT_LOG_INFO() << "REST API listening (read-only, HTTP Basic authentication as for MQTT) addr=" << Address.str();
        else if (Api->localEndpoint().address().is_loopback())
            DT_LOG_INFO() << "REST API listening (read-only, no authentication, local access only) addr=" << Address.str();
        else
            DT_LOG_WARN() << "REST API listening WITHOUT authentication on a non-local address: everyone who can reach it "
                             "can read the whole history; enable MQTT authentication, bind to localhost or use a reverse "
                             "proxy addr="
                          << Address.str();
    }

    void ServerApp::startInternal(const Config &Configuration, std::shared_ptr<TwinBackend> TheBackend)
    {
        Backend = std::move(TheBackend);

        // Certificate and key are read now, so a wrong path stops the start before anything else is set up.
        std::optional<BrokerTls> Tls;
        try
        {
            Tls = BrokerTls::fromOptions(Configuration.Mqtt.CertChain, Configuration.Mqtt.CertPrivateKey);
        }
        catch (const std::exception &Error)
        {
            fail(std::string("cannot set up TLS for the MQTT broker: ") + Error.what());
        }
        if (Tls)
            DT_LOG_INFO() << "MQTT broker runs with TLS: clients have to connect with TLS (certificate and key are read at "
                             "start only) cert_chain="
                          << Configuration.Mqtt.CertChain;
        else
            DT_LOG_INFO() << "MQTT broker runs in plain text (no TLS): set instance.mqtt.cert_chain and "
                             "instance.mqtt.cert_private_key to enable TLS";

        std::shared_ptr<Authenticator> Auth = makeAuthenticator(Configuration);
        // ONE login throttle for MQTT and the REST API (the same failure budget), created before either of them starts.
        std::shared_ptr<LoginThrottle> Throttle;
        if (Auth)
            Throttle = LoginThrottle::create(Configuration.Mqtt.AuthThrottle);

        startBroker(Configuration, Auth, Throttle, std::move(Tls));

        if (Configuration.Sysml.ApplicationKey.empty())
        {
            DT_LOG_INFO() << "the session at the SysMLv2 server uses user name and password";
        }
        else
        {
            // the key itself is never logged
            DT_LOG_INFO() << "the session at the SysMLv2 server uses the application key (sysml.application_key) instead of "
                             "user name and password; no login request is made, so a wrong key is only noticed at the "
                             "first twin load";
            // the transport is decided by the port: https only for 443, plain http for every other port
            if (Configuration.Sysml.Port != 443)
                DT_LOG_WARN() << "the application key is sent with EVERY request to the SysMLv2 server, and this connection "
                                 "is plain HTTP (only port 443 uses TLS): use port 443 or a trusted network port="
                              << Configuration.Sysml.Port;
        }

        // The history store lives in the backend (the C++ core). It is configured before the twin logic starts: a twin
        // loaded earlier would not be recorded. A failure is logged ("history is NOT recorded") and not fatal.
        Monitor = StoreMonitor::start(Backend, storeSettings(Configuration.History));

        // The REST API follows the history store, like main.rs. (An earlier version started it first because the HTTP server
        // library ended the whole process when its own bind failed; the relay binds the address itself, so a taken port is
        // an ordinary start error, and the HTTP server only binds a loopback port that the system picks.)
        startApi(Configuration, Auth, Throttle);

        TwinOptions Options;
        Options.SysmlUrl = Configuration.Sysml.Url;
        Options.SysmlPort = Configuration.Sysml.Port;
        Options.Login = makeCredentials(Configuration.Sysml.Username, Configuration.Sysml.Password,
                                        Configuration.Sysml.ApplicationKey);
        Options.PublishDerivedValues = Configuration.Twin.PublishDerivedValues;
        Options.ReloadOnConnect = Configuration.Twin.ReloadOnConnect;
        TwinStartResult Started = TwinService::start(TheBroker->hub(), Backend, std::move(Options));
        if (!Started)
            fail(std::string("cannot start the twin logic: ") +
                 hubErrorMessage(Started.Error.value_or(HubError::Closed)));
        Twin = std::move(Started.Service);
    }

    void ServerApp::stopAll()
    {
        // Closing the broker closes the hub: the twin logic sees the end of its stream. The twin logic is stopped before
        // the store, so that no update arrives at a store that is shutting down.
        if (TheBroker)
        {
            TheBroker->shutdown();
            // the session store's writer or lock thread may have been detached (stuck in libpq)
            Abandoned = Abandoned || TheBroker->abandonedThreads();
        }
        // a connect() thread of the session store that was let go after its time limit
        Abandoned = Abandoned || PgSessionStore::setupThreadAbandoned();
        if (Twin)
        {
            Twin->stop();
            Abandoned = Abandoned || Twin->abandonedThreads();
        }
        if (Api)
        {
            Api->shutdown();
            Abandoned = Abandoned || Api->abandonedThreads();
        }
        if (Monitor)
        {
            Monitor->stop(StoreShutdownLimit);
            Abandoned = Abandoned || Monitor->abandonedThreads();
        }
    }

    void ServerApp::shutdown()
    {
        if (ShutDown)
            return;
        ShutDown = true;
        DT_LOG_INFO() << "shutting down";
        stopAll();
    }

    bool ServerApp::abandonedThreads() const
    {
        return Abandoned;
    }

    std::uint16_t ServerApp::mqttPort() const
    {
        return TheBroker->port();
    }

    std::optional<std::uint16_t> ServerApp::apiPort() const
    {
        if (!Api)
            return std::nullopt;
        return Api->port();
    }

    // ---- ShutdownSignals ----

    struct ShutdownSignals::State
    {
        std::mutex Mutex;
        std::condition_variable Cv;
        bool Requested = false;
        bool Finished = false;
        bool LoggedAgain = false;
    };

    namespace
    {
        void requestStop(ShutdownSignals::State &S);
    }

    struct ShutdownSignals::Impl
    {
        boost::asio::io_context Io;
        boost::asio::signal_set Signals{Io};
        std::thread Thread;
        std::shared_ptr<State> Shared;

        void arm()
        {
            // re-armed after every signal: the handlers are not removed while the shutdown runs
            Signals.async_wait([this](const boost::system::error_code &Error, int) {
                if (Error)
                    return;
                requestStop(*Shared);
                arm();
            });
        }
    };

    namespace
    {
        void requestStop(ShutdownSignals::State &S)
        {
            bool Again = false;
            {
                std::lock_guard Guard(S.Mutex);
                if (!S.Requested)
                    S.Requested = true;
                else if (!S.LoggedAgain)
                    S.LoggedAgain = Again = true;
            }
            S.Cv.notify_all();
            if (Again)
                DT_LOG_INFO() << "shutdown already in progress: further signals are ignored";
        }

#ifdef _WIN32
        std::mutex ActiveMutex;
        std::shared_ptr<ShutdownSignals::State> Active;

        BOOL WINAPI consoleCtrlHandler(DWORD Event)
        {
            return ShutdownSignals::handleConsoleEvent(Event) ? TRUE : FALSE;
        }
#endif
    }

    ShutdownSignals::ShutdownSignals(const std::function<void()> &Ready)
        : Shared(std::make_shared<State>()), Io(std::make_unique<Impl>())
    {
        Io->Shared = Shared;
        Io->Signals.add(SIGINT);
        Io->Signals.add(SIGTERM);
#ifdef SIGBREAK
        Io->Signals.add(SIGBREAK);
#endif
        Io->arm();
#ifdef _WIN32
        {
            std::lock_guard Guard(ActiveMutex);
            Active = Shared;
        }
        static const BOOL Installed = SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
        (void)Installed;
#endif
        Io->Thread = std::thread([Self = Io.get()] { Self->Io.run(); });
        if (Ready)
            Ready();
    }

    ShutdownSignals::~ShutdownSignals()
    {
#ifdef _WIN32
        {
            std::lock_guard Guard(ActiveMutex);
            if (Active == Shared)
                Active.reset();
        }
#endif
        Io->Io.stop();
        if (Io->Thread.joinable())
            Io->Thread.join();
    }

    void ShutdownSignals::wait()
    {
        std::unique_lock Guard(Shared->Mutex);
        Shared->Cv.wait(Guard, [&] { return Shared->Requested; });
    }

    bool ShutdownSignals::waitFor(std::chrono::milliseconds Timeout)
    {
        std::unique_lock Guard(Shared->Mutex);
        return Shared->Cv.wait_for(Guard, Timeout, [&] { return Shared->Requested; });
    }

    void ShutdownSignals::request()
    {
        requestStop(*Shared);
    }

    void ShutdownSignals::markFinished()
    {
        {
            std::lock_guard Guard(Shared->Mutex);
            Shared->Finished = true;
        }
        Shared->Cv.notify_all();
    }

#ifdef _WIN32
    bool ShutdownSignals::handleConsoleEvent(unsigned long Event, std::chrono::milliseconds MaxWait)
    {
        if (Event != CTRL_CLOSE_EVENT && Event != CTRL_LOGOFF_EVENT && Event != CTRL_SHUTDOWN_EVENT)
            return false;
        std::shared_ptr<State> S;
        {
            std::lock_guard Guard(ActiveMutex);
            S = Active;
        }
        if (!S)
            return false;
        DT_LOG_INFO() << "the console was closed or the session ends: stopping the server (Windows ends the process in about "
                         "5 seconds)";
        requestStop(*S);
        std::unique_lock Guard(S->Mutex);
        S->Cv.wait_for(Guard, MaxWait, [&] { return S->Finished; });
        return true;
    }
#endif

    void waitForSignal(const std::function<void()> &Ready)
    {
        ShutdownSignals Signals(Ready);
        Signals.wait();
    }

    int runServer(int Argc, const char *const *Argv)
    {
        int Code = 0;
        bool CurlReady = false;
        bool Abandoned = false;
        std::optional<ShutdownSignals> Signals;
        try
        {
            Log::initFromEnvironment();
            // curl_global_init is not thread-safe: it is done once, before any thread (broker, workers, twin) starts
            if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
            {
                DT_LOG_ERROR() << "cannot initialise libcurl";
                return 1;
            }
            CurlReady = true;

            std::vector<std::string> Args;
            for (int I = 0; I < Argc; ++I)
                Args.emplace_back(Argv[I]);
            std::unique_ptr<ServerApp> App;
            try
            {
                App = ServerApp::startFromArgs(Args, std::make_shared<FacadeBackend>());
            }
            catch (const ServerStartError &Error)
            {
                // logged where it happened
                Code = 1;
                Abandoned = Error.abandonedThreads();
            }
            if (App)
            {
                // the handlers stay installed until runServer returns: a second signal does not cut the shutdown short
                Signals.emplace();
                Signals->wait();
                App->shutdown();
                Signals->markFinished();
                Abandoned = App->abandonedThreads();
                if (Abandoned)
                    DT_LOG_WARN() << "a thread of a blocking call had to be abandoned: the process ends without waiting for it";
                // The objects are destroyed here (their threads are joined). After an abandoned thread (a backend call,
                // or a libpq call of the session store) they are left alone, and so are curl and the statics: the
                // process ends with quick_exit below instead of running curl_global_cleanup and static destruction.
                if (Abandoned)
                    (void)App.release();
                else
                    App.reset();
            }
        }
        catch (const std::exception &Error)
        {
            std::fprintf(stderr, "fatal: %s\n", Error.what());
            Code = 1;
        }
        catch (...)
        {
            std::fprintf(stderr, "fatal: unknown exception\n");
            Code = 1;
        }
        if (Abandoned)
        {
            // like the process exit of the Rust server: a thread that is stuck in a backend call is killed with the process
            std::fflush(stderr);
            std::fflush(stdout);
#ifdef __APPLE__
            std::_Exit(Code); // macOS has no std::quick_exit
#else
            std::quick_exit(Code);
#endif
        }
        if (CurlReady)
            curl_global_cleanup();
        return Code;
    }
}
