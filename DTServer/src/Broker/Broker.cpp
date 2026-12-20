#include "Broker/Broker.h"

#include <algorithm>
#include <exception>
#include <stdexcept>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>

#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        namespace asio = boost::asio;
        using asio::ip::tcp;

        /** Binds a dual stack listener (IPv6 socket that also takes IPv4); IPv4 only if that is not possible. */
        std::unique_ptr<tcp::acceptor> bindDualStack(asio::io_context &Io, std::uint16_t Port)
        {
            try
            {
                auto Acceptor = std::make_unique<tcp::acceptor>(Io);
                const tcp::endpoint Any(asio::ip::address_v6::any(), Port);
                Acceptor->open(Any.protocol());
                Acceptor->set_option(asio::ip::v6_only(false));
#ifndef _WIN32
                // (on Windows SO_REUSEADDR would let another process bind the same port)
                Acceptor->set_option(tcp::acceptor::reuse_address(true));
#endif
                Acceptor->bind(Any);
                Acceptor->listen(1024);
                return Acceptor;
            }
            catch (const boost::system::system_error &Failure)
            {
                DT_LOG_WARN() << "dual stack listener not available, falling back to IPv4: " << Failure.what();
            }
            auto Acceptor = std::make_unique<tcp::acceptor>(Io);
            const tcp::endpoint Any(asio::ip::address_v4::any(), Port);
            Acceptor->open(Any.protocol());
#ifndef _WIN32
            Acceptor->set_option(tcp::acceptor::reuse_address(true));
#endif
            Acceptor->bind(Any);
            Acceptor->listen(1024);
            return Acceptor;
        }
    }

    Broker::Broker() = default;

    std::unique_ptr<Broker> Broker::start(std::uint16_t Port, BrokerOptions Options)
    {
        // 0 is not a legal Receive Maximum (the CONNACK would announce it): callers of the library can pass it
        Options.Limits.ReceiveMaximum = std::max<std::uint16_t>(Options.Limits.ReceiveMaximum, 1);

        std::unique_ptr<Broker> Server(new Broker());
        Broker &Self = *Server;
        Self.Throttle = Options.SharedThrottle ? Options.SharedThrottle : LoginThrottle::create(Options.Throttle);
        Self.Store = Options.Store;
        if (Options.Auth)
            Self.AuthPool = std::make_unique<asio::thread_pool>(std::max<std::size_t>(Options.AuthThreads, 1));
        Self.Guard.emplace(Self.Io.get_executor());
        Self.IoRunning = true;
        Self.IoThread = std::thread([&Self] { Self.Io.run(); });
        Self.IoThreadId = Self.IoThread.get_id();

        std::promise<void> Ready;
        std::future<void> Done = Ready.get_future();
        const bool WithTls = Options.Tls.has_value();
        const bool WithAuth = static_cast<bool>(Options.Auth);
        const ProtocolMode Mode = Options.Protocol;
        asio::post(Self.Io, [&Self, &Ready, &Options, Port] {
            try
            {
                Self.Acceptor = bindDualStack(Self.Io, Port);
                Self.LocalEndpoint = Self.Acceptor->local_endpoint();

                BrokerCoreOptions CoreOptions;
                CoreOptions.Limits = Options.Limits;
                CoreOptions.Protocol = Options.Protocol;
                CoreOptions.EnforceSessionOwner = static_cast<bool>(Options.Auth);
                CoreOptions.Store = Options.Store;
                CoreOptions.Initial = std::move(Options.Initial);
                CoreOptions.Clock = std::move(Options.Clock);
                CoreOptions.SweepInterval = Options.SweepInterval;
                Self.Core = BrokerCore::create(Self.Io.get_executor(), std::move(CoreOptions));

                auto Env = std::make_shared<ConnectionEnv>();
                Env->Core = Self.Core;
                Env->Auth = Options.Auth;
                Env->Throttle = Self.Throttle;
                if (Self.AuthPool)
                    Env->AuthExecutor = Self.AuthPool->get_executor();
                Env->Stop = std::make_shared<StopSignal>();
                Env->Alive = std::make_shared<AliveCounter>();
                Env->Tls = std::move(Options.Tls);
                Self.Env = std::move(Env);
                Self.startAccepting();
                // last: the sweeper is a timer that keeps the io_context running. Nothing that can fail comes after it, so
                // a failed start leaves nothing behind that the join of the io thread would wait for.
                Self.Core->startSweeper();
                Ready.set_value();
            }
            catch (...)
            {
                // nothing may keep the io thread alive: no sweeper, no acceptor
                try
                {
                    if (Self.Core)
                        Self.Core->shutdown();
                    if (Self.Acceptor)
                    {
                        boost::system::error_code Ignored;
                        Self.Acceptor->close(Ignored);
                    }
                }
                catch (...)
                {
                }
                Ready.set_exception(std::current_exception());
            }
        });
        try
        {
            Done.get();
        }
        catch (...)
        {
            Self.Guard.reset();
            Self.IoThread.join();
            Self.IoRunning = false;
            Self.ShutDown = true;
            throw;
        }
        DT_LOG_INFO() << "MQTT broker listening on " << Self.LocalEndpoint << " protocol=" << protocolModeToString(Mode)
                      << " authentication=" << (WithAuth ? "true" : "false") << " tls=" << (WithTls ? "true" : "false");
        return Server;
    }

    Broker::~Broker()
    {
        if (IoThread.joinable() && onOwnIoThread())
        {
            // The thread cannot join itself and the io_context cannot be destroyed under it: no way to go on.
            DT_LOG_ERROR() << "the MQTT broker is destroyed on its own io thread; this cannot work";
            std::terminate();
        }
        shutdown();
        if (AuthPool)
        {
            AuthPool->stop();
            AuthPool->join();
        }
    }

    template <typename Result, typename Function>
    Result Broker::onIoThread(Function Task, Result Fallback) const
    {
        if (!IoRunning.load())
            return Fallback;
        auto Promise = std::make_shared<std::promise<Result>>();
        std::future<Result> Future = Promise->get_future();
        asio::post(Io, [Promise, Task = std::move(Task)]() mutable {
            try
            {
                Promise->set_value(Task());
            }
            catch (...)
            {
                Promise->set_exception(std::current_exception());
            }
        });
        return Future.get();
    }

    std::size_t Broker::subscriptionCount() const
    {
        if (onOwnIoThread())
            throw std::logic_error("Broker::subscriptionCount() must not be called on the io thread of the broker");
        std::lock_guard Lock(ShutdownMutex);
        return onIoThread<std::size_t>([this] { return Core->subscriptionCount(); }, 0);
    }

    std::size_t Broker::clientCount() const
    {
        if (onOwnIoThread())
            throw std::logic_error("Broker::clientCount() must not be called on the io thread of the broker");
        std::lock_guard Lock(ShutdownMutex);
        return onIoThread<std::size_t>([this] { return Core->clientCount(); }, 0);
    }

    void Broker::beginShutdown()
    {
        Env->Stop->stop();
        boost::system::error_code Ignored;
        Acceptor->close(Ignored);
        Core->close();
        // like Rust (mod.rs shutdown): the sweeper ends before the wait for the connections
        Core->stopSweeper();
    }

    void Broker::shutdown()
    {
        if (onOwnIoThread())
        {
            DT_LOG_ERROR() << "Broker::shutdown() called on the io thread of the broker: ignored (it would wait for itself)";
            return;
        }
        std::lock_guard Lock(ShutdownMutex);
        if (ShutDown)
            return;
        ShutDown = true;
        onIoThread<bool>(
            [this] {
                beginShutdown();
                return true;
            },
            true);
        if (!Env->Alive->waitForZero(std::chrono::seconds(5)))
            DT_LOG_WARN() << "not all sessions ended within 5 seconds";
        onIoThread<bool>(
            [this] {
                Core->shutdown();
                return true;
            },
            true);
        // The sessions have written their last changes (disconnect times, ...): the store keeps them now, and completes
        // every barrier it still holds, so nothing is parked outside the io_context when it drains.
        if (Store)
            Store->shutdown(std::chrono::seconds(5));
        Guard.reset();
        if (IoThread.joinable())
            IoThread.join();
        IoRunning = false;
        DT_LOG_INFO() << "MQTT broker stopped";
    }

    void Broker::startAccepting()
    {
        asio::co_spawn(Io, acceptLoop(), [this](std::exception_ptr Failure) {
            if (!Failure)
                return;
            try
            {
                std::rethrow_exception(Failure);
            }
            catch (const std::exception &Error)
            {
                DT_LOG_ERROR() << "MQTT accept loop failed: " << Error.what();
            }
            catch (...)
            {
                DT_LOG_ERROR() << "MQTT accept loop failed with an unknown exception";
            }
            if (Env->Stop->stopped() || !Acceptor->is_open())
                return;
            // the same pause as after a failed accept, then the loop starts again
            auto Pause = std::make_shared<asio::steady_timer>(Io);
            Pause->expires_after(std::chrono::milliseconds(100));
            Pause->async_wait([this, Pause](const boost::system::error_code &) {
                if (!Env->Stop->stopped() && Acceptor->is_open())
                    startAccepting();
            });
        });
    }

    asio::awaitable<void> Broker::acceptLoop()
    {
        for (;;)
        {
            boost::system::error_code Ec;
            tcp::socket Socket = co_await Acceptor->async_accept(asio::redirect_error(asio::use_awaitable, Ec));
            if (Env->Stop->stopped())
                break;
            if (Ec)
            {
                if (Ec == asio::error::operation_aborted)
                    break;
                // Back off briefly to avoid a busy loop, e.g. when out of file handles.
                DT_LOG_WARN() << "MQTT accept failed: " << Ec.message();
                asio::steady_timer Pause(Io);
                Pause.expires_after(std::chrono::milliseconds(100));
                boost::system::error_code Ignored;
                co_await Pause.async_wait(asio::redirect_error(asio::use_awaitable, Ignored));
                continue;
            }
            acceptOne(std::move(Socket));
        }
    }

    void Broker::acceptOne(tcp::socket Socket)
    {
        boost::system::error_code Ec;
        const tcp::endpoint Peer = Socket.remote_endpoint(Ec);
        if (Ec)
            return;
        const IpAddress Key = peerKey(Peer);
        std::optional<ConnectionPermit> Permit = Core->tracker()->acquirePermit(Key);
        if (!Permit)
        {
            DT_LOG_WARN() << "MQTT connection rejected (connection limit) ip=" << Key;
            return; // the socket closes
        }
        Socket.set_option(tcp::no_delay(true), Ec);
        // The wait for CONNECT starts now, a TLS handshake counts against it: a client that does not finish it in time is
        // dropped like one that stays silent after the TCP connect.
        const auto Deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(Core->limits().ConnectTimeoutSeconds);
        asio::co_spawn(Io, serveConnection(std::move(Socket), Peer, Env, std::move(*Permit), Deadline),
                       [](std::exception_ptr Failure) {
                           if (!Failure)
                               return;
                           try
                           {
                               std::rethrow_exception(Failure);
                           }
                           catch (const std::exception &Error)
                           {
                               DT_LOG_ERROR() << "connection task ended by an exception: " << Error.what();
                           }
                           catch (...)
                           {
                               DT_LOG_ERROR() << "connection task ended by an unknown exception";
                           }
                       });
    }
}
