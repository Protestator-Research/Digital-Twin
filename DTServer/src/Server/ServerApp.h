#pragma once

// The start-up and shutdown sequence of the server. Port of DTServerRust/src/main.rs, split from main() so that it can
// be tested: main() only sets up the process (logger, curl, signals, exit codes), everything else is here.
//
//     Config C = Config::fromMain(Argc, Argv);
//     auto App = ServerApp::start(C, std::make_shared<FacadeBackend>());   // throws ServerStartError (already logged)
//     ShutdownSignals Signals;                                              // handlers stay until the end
//     Signals.wait();
//     App->shutdown();
//     if (App->abandonedThreads()) std::quick_exit(0);                      // std::_Exit(0) on macOS
//
// START ORDER (the one of main.rs): TLS files, authenticator (and the one login throttle MQTT and the REST API share),
// session store, broker, history store, REST API, twin service. A failure of any of these stops the start: the parts that
// already run are shut down (in the order of main.rs) and ServerStartError is thrown, after the error was logged with the
// wording of the Rust server. The REST API fails after the broker and the history store started when it has no database,
// an address or a database URL that is invalid, a listen address that is taken (it binds the address itself, so that is an
// ordinary error and nothing of the API is left running) or when it was started before in this process (see ONE START
// below). Then what runs is stopped again. The login to the Structura server is part of TwinService::start (it runs in the background and is never fatal); a
// history store that cannot be configured is only logged ("history is NOT recorded").
//
// SHUTDOWN (shutdown(), also run by the destructor; idempotent): "shutting down", the broker (it closes the hub, so the
// twin logic sees the end of its stream; connections end, the session store writes its queue: 5 s + 5 s), the twin
// service (forwarders drain 5 s, twins released 5 s, margin 5 s), the REST API (5 s), the history store (10 s). This is
// the order of main.rs. A backend call cannot be cancelled: if a thread had to be abandoned (twin service, history
// store, REST API worker, a thread of the PostgreSQL session store that is stuck in libpq, also a connect thread of the
// session store that was let go after a timeout) abandonedThreads() is true and the process has to end with
// std::quick_exit, without static destruction and curl_global_cleanup.
//
// ONE START WITH THE REST API PER PROCESS: the HTTP server behind the API's relay (Drogon) can be started once per process
// (see ApiService.h). A server started with `run.api.listen` can be shut down, but no second one with the API can be started
// in the same process: that start fails with "cannot start the REST API: ... only once per process" (after the broker and the
// history store were started, which are then stopped again). A start that fails on the listen address (taken port) does not
// use up that one start. Without `run.api.listen` any number of servers can run one after the other (the tests do that).
//
// No secret (password, application key, database URL) is part of a log line or of ServerStartError::what().

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "Api/ApiService.h"
#include "Auth/Authenticator.h"
#include "Broker/Broker.h"
#include "Config/ServerConfig.h"
#include "Twin/StoreMonitor.h"
#include "Twin/TwinBackend.h"
#include "Twin/TwinService.h"

namespace DIGITAL_TWIN_SERVER
{
    /** The server could not start (exit code 1). The message is the one that was logged as error. */
    class ServerStartError : public std::runtime_error
    {
    public:
        explicit ServerStartError(const std::string &Message, bool AbandonedThreads = false)
            : std::runtime_error(Message), Abandoned(AbandonedThreads)
        {
        }
        /** True if stopping the parts that already ran had to abandon a thread (the process must end with quick_exit). */
        bool abandonedThreads() const { return Abandoned; }

    private:
        bool Abandoned;
    };

    class ServerApp
    {
    public:
        /**
         * Starts everything described at the top of this file. `Backend` is the model backend (FacadeBackend in the
         * executable, a fake in tests). Throws ServerStartError; nothing is left running in that case.
         */
        static std::unique_ptr<ServerApp> start(const Config &Configuration, std::shared_ptr<TwinBackend> Backend);

        /**
         * Reads the configuration from the arguments of main() (first element: program name) and the environment,
         * logs it (secrets redacted) and starts. A configuration error is logged as error and thrown as
         * ServerStartError.
         */
        static std::unique_ptr<ServerApp> startFromArgs(const std::vector<std::string> &Args,
                                                        std::shared_ptr<TwinBackend> Backend,
                                                        const EnvLookup &Env = systemEnvironment());

        ServerApp(const ServerApp &) = delete;
        ServerApp &operator=(const ServerApp &) = delete;
        ~ServerApp();

        /** See the top of this file. Blocks for at most about 45 seconds, only after a hang. */
        void shutdown();

        /** True if shutdown() had to abandon a thread: end the process with std::quick_exit. Valid after shutdown(). */
        bool abandonedThreads() const;

        /** The port of the MQTT listener (the real one if the configuration said 0). */
        std::uint16_t mqttPort() const;
        /** The port of the REST API; nullopt if it is disabled. */
        std::optional<std::uint16_t> apiPort() const;
        /** The broker (tests look at its state). */
        Broker &broker() { return *TheBroker; }
        /** The twin service. */
        TwinService &twin() { return *Twin; }
        /** True if the history store was configured. */
        bool historyRunning() const { return Monitor != nullptr; }

    private:
        ServerApp() = default;

        /** Logs `Message` as error, shuts down what runs and throws ServerStartError. */
        [[noreturn]] void fail(const std::string &Message);
        void startInternal(const Config &Configuration, std::shared_ptr<TwinBackend> Backend);
        std::shared_ptr<Authenticator> makeAuthenticator(const Config &Configuration);
        void startBroker(const Config &Configuration, std::shared_ptr<Authenticator> Auth, std::shared_ptr<LoginThrottle> Throttle,
                         std::optional<BrokerTls> Tls);
        /** The shutdown steps in the order of main.rs; never throws. */
        void stopAll();
        void startApi(const Config &Configuration, std::shared_ptr<Authenticator> Auth, std::shared_ptr<LoginThrottle> Throttle);

        std::shared_ptr<TwinBackend> Backend;
        std::unique_ptr<Broker> TheBroker;
        std::unique_ptr<StoreMonitor> Monitor;
        std::unique_ptr<ApiService> Api;
        std::unique_ptr<TwinService> Twin;
        bool ShutDown = false;
        bool Abandoned = false;
    };

    /**
     * The requests to stop the process. The handlers for SIGINT (Ctrl-C), SIGTERM and, on Windows, SIGBREAK (Ctrl-Break)
     * are installed by the constructor and stay installed until the destructor, so that a second signal DURING the
     * shutdown does not end the process (like main.rs, where the handlers stay and the shutdown completes): later signals
     * are logged once ("shutdown already in progress") and otherwise ignored.
     *
     * On Windows a console handler (SetConsoleCtrlHandler) additionally treats CTRL_CLOSE_EVENT (the console window is
     * closed), CTRL_LOGOFF_EVENT and CTRL_SHUTDOWN_EVENT like a signal: it requests the stop and blocks until
     * markFinished() was called or about 4.5 seconds passed. Windows ends the process about 5 seconds after the handler
     * was entered whatever it does, so after closing the console window only ~5 seconds remain: a shutdown that needs
     * longer (the session store flush, the history store, a hanging backend call) is cut off then.
     *
     *     ShutdownSignals Signals;      // handlers installed
     *     Signals.wait();               // first request
     *     App->shutdown();
     *     Signals.markFinished();       // releases a blocked console handler
     */
    class ShutdownSignals
    {
    public:
        /** `Ready` is called once the handlers are installed (tests raise a signal only after that). */
        explicit ShutdownSignals(const std::function<void()> &Ready = {});
        ShutdownSignals(const ShutdownSignals &) = delete;
        ShutdownSignals &operator=(const ShutdownSignals &) = delete;
        ~ShutdownSignals();

        /** Blocks until the first request arrived. */
        void wait();
        /** Blocks for at most `Timeout`; true if a request arrived. */
        bool waitFor(std::chrono::milliseconds Timeout);
        /** The same as a signal: the first call releases wait(), later ones are logged once and ignored. */
        void request();
        /** The shutdown is complete: a console handler that waits for it returns. */
        void markFinished();

#ifdef _WIN32
        /**
         * What the Windows console handler does for `Event` (CTRL_CLOSE_EVENT = 2, CTRL_LOGOFF_EVENT = 5,
         * CTRL_SHUTDOWN_EVENT = 6): true if it handled the event (request + wait up to `MaxWait` for markFinished()),
         * false for every other event (Ctrl-C and Ctrl-Break are handled as signals). Public for tests.
         */
        static bool handleConsoleEvent(unsigned long Event, std::chrono::milliseconds MaxWait = std::chrono::milliseconds(4500));
#endif

        /** Implementation details (defined in ServerApp.cpp). */
        struct State;
        struct Impl;

    private:
        std::shared_ptr<State> Shared;
        std::unique_ptr<Impl> Io;
    };

    /**
     * Blocks until SIGINT (Ctrl-C), SIGTERM or, on Windows, SIGBREAK arrives; the handlers are removed again on return
     * (runServer keeps a ShutdownSignals alive instead). `Ready` is called once the handlers are installed.
     */
    void waitForSignal(const std::function<void()> &Ready = {});

    /**
     * The whole program: logger, curl, configuration, start, wait for a signal, shutdown. Returns the exit code (0 after
     * a clean stop, 1 if the start failed). Ends the process with std::quick_exit(code) (std::_Exit on macOS) if a thread
     * was abandoned. No exception escapes.
     */
    int runServer(int Argc, const char *const *Argv);
}
