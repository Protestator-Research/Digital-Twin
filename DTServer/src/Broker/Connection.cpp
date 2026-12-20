#include "Broker/Connection.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include <boost/asio/buffer.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/write.hpp>

#include "Broker/Topic.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    std::string quotedForLog(std::string_view Text)
    {
        std::string Out = "\"";
        for (const char C : Text)
        {
            const auto U = static_cast<unsigned char>(C);
            if (C == '"' || C == '\\')
            {
                Out += '\\';
                Out += C;
            }
            else if (U < 0x20 || U == 0x7F)
            {
                char Hex[8];
                std::snprintf(Hex, sizeof(Hex), "\\x%02x", static_cast<unsigned>(U));
                Out += Hex;
            }
            else
                Out += C;
        }
        Out += '"';
        return Out;
    }

    namespace
    {

        namespace asio = boost::asio;
        using asio::awaitable;
        using asio::ip::tcp;
        using Clock = std::chrono::steady_clock;
        using namespace asio::experimental::awaitable_operators;
        using namespace std::chrono_literals;

        /** How long before the CONNECT deadline a running login check is given up, to leave time for the CONNACK. */
        constexpr std::chrono::milliseconds AuthMargin{500};
        /** Longest client identifier and user name in bytes; both are stored with the session. */
        constexpr std::size_t MaxIdentityLen = 1024;
        constexpr const char *QueueFull = "control packet queue overflow";
        /** How long the writer may take to finish after the connection ended. */
        constexpr std::chrono::milliseconds WriterGrace{2000};
        /** After our last byte, the peer may still send: it is read (and dropped) for this long so that the close does not become a reset. */
        constexpr std::chrono::milliseconds LingerTime{250};
        /** How long a TLS connection waits for the peer's close_notify after sending its own. */
        constexpr std::chrono::milliseconds CloseNotifyWait{250};

        /** Completion handler of a detached coroutine: an exception that escaped it is logged, not lost. */
        inline auto logEscaped(const char *What)
        {
            return [What](std::exception_ptr Failure) {
                if (!Failure)
                    return;
                try
                {
                    std::rethrow_exception(Failure);
                }
                catch (const std::exception &Error)
                {
                    DT_LOG_ERROR() << What << " ended by an exception: " << Error.what();
                }
                catch (...)
                {
                    DT_LOG_ERROR() << What << " ended by an unknown exception";
                }
            };
        }

        /** Why a connection ended, with an optional last packet for the client. */
        struct End
        {
            const char *Why = "";
            /** Last packet for the client: the CONNACK of a refused CONNECT. */
            std::optional<WireBytes> Goodbye;
            /** MQTT 5 DISCONNECT reason code, sent to connected MQTT 5 clients. 3.1.1 connections are just closed. */
            std::optional<std::uint8_t> Reason;
            /** Let the writer flush the queued messages before closing. False for slow or broken connections. */
            bool Flush = true;

            static End closed(const char *Why) { return End{Why, std::nullopt, std::nullopt, true}; }
            static End closedWith(const char *Why, std::uint8_t Reason) { return End{Why, std::nullopt, Reason, true}; }
            static End abandoned(const char *Why) { return End{Why, std::nullopt, std::nullopt, false}; }
            static End refused(const char *Why, WireBytes Connack) { return End{Why, std::move(Connack), std::nullopt, true}; }
        };

        /** The writer interface of runWriter over an Asio stream. */
        template <typename Stream>
        struct StreamWriter
        {
            Stream &Socket;

            awaitable<bool> write(std::span<const std::uint8_t> Data)
            {
                boost::system::error_code Ec;
                co_await asio::async_write(Socket, asio::buffer(Data.data(), Data.size()),
                                           asio::redirect_error(asio::use_awaitable, Ec));
                co_return !Ec;
            }

            // Asio streams do not buffer between calls: what async_write completed is out.
            awaitable<bool> flush() { co_return true; }

            awaitable<void> shutdown()
            {
                boost::system::error_code Ec;
                if constexpr (!std::is_same_v<Stream, tcp::socket>)
                {
                    // close_notify. DEVIATION from the Rust server: tokio-rustls sends it and does not wait for the peer's
                    // close_notify at all. Here the wait for the answer is capped at CloseNotifyWait so that a peer that
                    // never answers delays the end of the connection only a moment (the writer holds the connection open
                    // until it returns; the linger read of finish() follows).
                    co_await Socket.async_shutdown(
                        asio::cancel_after(CloseNotifyWait, asio::redirect_error(asio::use_awaitable, Ec)));
                }
                Socket.lowest_layer().shutdown(tcp::socket::shutdown_send, Ec);
                co_return;
            }
        };

        /** The state of the connection that is known after CONNECT. */
        struct State
        {
            bool Connected = false;
            std::shared_ptr<ClientSession> Session;
            std::string ClientId;
            /** 1.5 times the keep alive of the client; nullopt (keep alive 0) disables the check. */
            std::optional<std::chrono::milliseconds> KeepAlive;
            /** Version of the CONNECT; 3.1.1 until then, so that nothing is parsed as MQTT 5 before the client asked for it. */
            ProtocolVersion Version = ProtocolVersion::V311;
            IpAddress PeerIp;
        };

        std::string generateClientId(std::uint64_t ConnId)
        {
            const auto Nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
            char Text[64];
            std::snprintf(Text, sizeof(Text), "dt-%llx-%llu", static_cast<unsigned long long>(Nanos),
                          static_cast<unsigned long long>(ConnId));
            return Text;
        }

        struct AuthJob
        {
            bool Done = false;
            AuthOutcome Result;
        };

        template <typename Stream>
        class Connection : public std::enable_shared_from_this<Connection<Stream>>
        {
        public:
            Connection(Stream Socket, tcp::endpoint Peer, std::shared_ptr<const ConnectionEnv> Env, ConnectionPermit Permit,
                       Clock::time_point ConnectDeadline)
                : Socket(std::move(Socket)),
                  Peer(Peer),
                  Env(std::move(Env)),
                  Permit(std::move(Permit)),
                  ConnectDeadline(ConnectDeadline),
                  Main(std::make_shared<WakeSignal>(this->Env->Core->executor())),
                  Queue(std::make_shared<WriterQueue>(this->Env->Core->executor())),
                  Space(this->Env->Core->executor()),
                  ConnId(this->Env->Core->nextConnId())
            {
                // counted until the object is gone: no coroutine (reader, writer, barrier handler) keeps it any longer
                AliveToken.emplace(this->Env->Alive);
                State.PeerIp = peerKey(Peer);
                Out = SessionOut::create(std::make_shared<QueueSink>(Queue, [Wake = Main] { Wake->notify(); }),
                                         this->Env->Core->limits().MaxPendingSendBytes,
                                         this->Env->Core->limits().MaxConsecutiveSendOverflows, this->Env->Core->executor());
            }

            /** Runs the connection to its end. */
            static awaitable<void> run(std::shared_ptr<Connection> Self)
            {
                const auto Executor = co_await asio::this_coro::executor;
                Self->Env->Stop->add(Self->ConnId, [Wake = Self->Main] { Wake->notify(); });
                asio::co_spawn(Executor, writerTask(Self), logEscaped("connection writer"));
                asio::co_spawn(Executor, readPump(Self), logEscaped("connection read pump"));
                End Ended = End::abandoned("internal error");
                try
                {
                    Ended = co_await Self->drive();
                }
                catch (const std::exception &Failure)
                {
                    DT_LOG_ERROR() << "connection failed with an exception conn=" << Self->ConnId << ": " << Failure.what();
                }
                catch (...)
                {
                    DT_LOG_ERROR() << "connection failed with an unknown exception conn=" << Self->ConnId;
                }
                // finish() never throws and always releases what the connection holds
                co_await Self->finish(std::move(Ended));
            }

        private:
            // --- writer and reader pump ---

            static awaitable<void> writerTask(std::shared_ptr<Connection> Self)
            {
                try
                {
                    StreamWriter<Stream> Writer{Self->Socket};
                    co_await runWriter(Writer, Self->Out, Self->Queue);
                }
                catch (const std::exception &Failure)
                {
                    DT_LOG_ERROR() << "connection writer failed conn=" << Self->ConnId << ": " << Failure.what();
                }
                catch (...)
                {
                    DT_LOG_ERROR() << "connection writer failed with an unknown exception conn=" << Self->ConnId;
                }
                // whatever happened: later sends are refused and the connection learns that the writer is gone
                Self->Queue->markDone();
                Self->WriterFinished = true;
                Self->Main->notify();
            }

            static awaitable<void> readPump(std::shared_ptr<Connection> Self)
            {
                try
                {
                    const std::size_t Cap = static_cast<std::size_t>(Self->Env->Core->limits().MaxPacketSize) + 65'536;
                    std::array<std::uint8_t, 16'384> Chunk;
                    for (;;)
                    {
                        // Space is notified by drive() when it consumed data and by finish() (Ending), the only ways
                        // the buffer can shrink or the connection can end: the wait cannot be forgotten.
                        while (Self->Buffer.size() >= Cap && !Self->Ending)
                            co_await Self->Space.wait();
                        boost::system::error_code Ec;
                        const std::size_t N = co_await Self->Socket.async_read_some(
                            asio::buffer(Chunk.data(), Chunk.size()), asio::redirect_error(asio::use_awaitable, Ec));
                        if (Ec)
                        {
                            Self->ReadFailed = Ec != asio::error::eof && Ec != asio::ssl::error::stream_truncated;
                            break;
                        }
                        if (Self->Ending)
                            continue;
                        Self->Buffer.append(std::span<const std::uint8_t>(Chunk.data(), N));
                        if (Self->State.Connected)
                            Self->resetKeepAlive();
                        Self->Main->notify();
                    }
                }
                catch (const std::exception &Failure)
                {
                    DT_LOG_ERROR() << "connection read pump failed conn=" << Self->ConnId << ": " << Failure.what();
                    Self->ReadFailed = true;
                }
                catch (...)
                {
                    DT_LOG_ERROR() << "connection read pump failed with an unknown exception conn=" << Self->ConnId;
                    Self->ReadFailed = true;
                }
                Self->ReadEnded = true;
                Self->Main->notify();
            }

            void resetKeepAlive()
            {
                Deadline = State.KeepAlive ? std::optional<Clock::time_point>(Clock::now() + *State.KeepAlive) : std::nullopt;
            }

            // --- ending ---

            /**
             * Ends the connection. Never throws and always releases what the connection holds (session attachment,
             * socket, stop registration, permit), whatever happens on the way.
             */
            awaitable<void> finish(End Ended)
            {
                // First of all: nothing may wait for the connection any more. The read pump drops what arrives and is
                // woken if it waits for room in the buffer (it is the only coroutine that waits without a reason that
                // would end with the connection).
                Ending = true;
                Space.notify();
                try
                {
                    co_await endGracefully(std::move(Ended));
                }
                catch (const std::exception &Failure)
                {
                    logQuietly("failed while ending", Failure.what());
                }
                catch (...)
                {
                    logQuietly("failed while ending", "unknown exception");
                }
                release();
                co_return;
            }

            void logQuietly(const char *What, const char *Detail) noexcept
            {
                try
                {
                    DT_LOG_ERROR() << "connection " << What << " conn=" << ConnId << ": " << Detail;
                }
                catch (...)
                {
                }
            }

            /** Closes the socket and gives back the permit and the stop registration. Does not throw. */
            void release() noexcept
            {
                Ending = true;
                Space.notify();
                try
                {
                    Queue->markDone();
                }
                catch (...)
                {
                }
                boost::system::error_code Unused;
                Socket.lowest_layer().close(Unused);
                try
                {
                    Env->Stop->remove(ConnId);
                }
                catch (...)
                {
                }
                Permit.reset();
            }

            awaitable<void> endGracefully(End Ended)
            {
                if (State.Session)
                    Env->Core->detach(State.Session, ConnId);
                DT_LOG_INFO() << "connection closed conn=" << ConnId << " peer=" << Peer << " client_id=" << quotedForLog(State.ClientId)
                              << " reason=" << Ended.Why;
                if (Ended.Flush)
                {
                    std::optional<WireBytes> Goodbye = std::move(Ended.Goodbye);
                    // only a connected MQTT 5 client understands a server DISCONNECT
                    if (!Goodbye && Ended.Reason && Out->version() == ProtocolVersion::V5)
                        Goodbye = encodeDisconnect(*Ended.Reason);
                    Out->close(std::move(Goodbye));
                    const auto Until = Clock::now() + WriterGrace;
                    while (!WriterFinished && Clock::now() < Until)
                        co_await Main->wait(Until);
                    if (!WriterFinished)
                        DT_LOG_DEBUG() << "conn=" << ConnId << " writer did not finish in time, connection dropped";
                    else
                    {
                        // The peer may have more in flight: read and drop it until it closes (or a moment has passed),
                        // so that closing does not turn into a reset that throws away our last packet.
                        const auto LingerUntil = Clock::now() + LingerTime;
                        while (!ReadEnded && Clock::now() < LingerUntil)
                            co_await Main->wait(LingerUntil);
                    }
                }
                co_return;
            }

            End kickEnd() const
            {
                if (Out->kicked() == KickReason::TakenOver)
                    return End::closedWith("session taken over", DisconnectReason::SessionTakenOver);
                if (Out->kicked() == KickReason::StoreUnavailable)
                {
                    // Like the CONNECT that waits for the store (Rust wait_for_store), but the connection is up: there is
                    // no CONNACK to refuse with. MQTT 5 clients get a DISCONNECT, 3.1.1 connections are just closed.
                    DT_LOG_WARN() << "session store unavailable, closing connection conn=" << ConnId
                                  << " client_id=" << quotedForLog(State.ClientId);
                    if (Env->Stop->stopped() || Env->Core->isClosed())
                        return shuttingDown();
                    return End::closedWith("session store unavailable", DisconnectReason::UnspecifiedError);
                }
                DT_LOG_WARN() << "disconnecting slow client client_id=" << quotedForLog(State.ClientId);
                return End::abandoned("send queue overflow");
            }

            End shuttingDown() const
            {
                return End::closedWith("server shutting down", DisconnectReason::ServerShuttingDown);
            }

            /** The conditions that end a connection however it is waiting, nullopt if none holds. */
            std::optional<End> interrupted() const
            {
                if (Env->Stop->stopped())
                    return shuttingDown();
                if (Out->kicked())
                    return kickEnd();
                if (Queue->done())
                    return End::abandoned("write failed");
                return std::nullopt;
            }

            // --- reading ---

            /**
             * Holds back the next packet while many acknowledgements wait for the store, so a client that pipelines
             * PUBLISH packets cannot make them pile up in memory. The keep alive does not run meanwhile.
             */
            awaitable<std::optional<End>> waitForAcks(std::size_t Limit)
            {
                for (;;)
                {
                    if (Out->deferred() <= Limit)
                        co_return std::nullopt;
                    if (auto Ended = interrupted())
                        co_return Ended;
                    co_await Main->wait();
                }
            }

            awaitable<End> drive()
            {
                const BrokerLimits &Limits = Env->Core->limits();
                const std::size_t DeferredLimit = 2 * static_cast<std::size_t>(Limits.ReceiveMaximum) + 16;
                Deadline = ConnectDeadline;
                for (;;)
                {
                    for (;;)
                    {
                        if (Out->deferred() > DeferredLimit)
                        {
                            if (auto Ended = co_await waitForAcks(DeferredLimit))
                                co_return std::move(*Ended);
                            if (State.Connected)
                                resetKeepAlive();
                        }
                        DecodeResult Result = decode(Buffer, Limits.MaxPacketSize, State.Version);
                        Space.notify();
                        if (const auto *Failure = std::get_if<DecodeError>(&Result))
                            co_return decodeFailure(*Failure);
                        auto *Decoded = std::get_if<Packet>(&Result);
                        if (!Decoded)
                            break;
                        std::optional<End> Ended;
                        if (auto *First = std::get_if<Connect>(Decoded); First && !State.Connected)
                            Ended = co_await handleConnect(std::move(*First));
                        else
                            Ended = handlePacket(std::move(*Decoded));
                        if (Ended)
                            co_return std::move(*Ended);
                        if (State.Connected)
                            resetKeepAlive();
                    }
                    if (auto Ended = interrupted())
                        co_return std::move(*Ended);
                    if (ReadEnded)
                        co_return End::closed(ReadFailed ? "read error" : "closed by peer");
                    if (Deadline && Clock::now() >= *Deadline)
                    {
                        if (State.Connected)
                            co_return End::closedWith("keep alive timeout", DisconnectReason::KeepAliveTimeout);
                        co_return End::closed("CONNECT timeout");
                    }
                    co_await Main->wait(Deadline);
                }
            }

            End decodeFailure(const DecodeError &Failure) const
            {
                DT_LOG_DEBUG() << "closing connection after invalid packet: " << describe(Failure);
                // In 3.1.1 a protocol violation is answered by closing the network connection, in MQTT 5 by a DISCONNECT
                // with a reason code first (added later for connected MQTT 5 clients only). The one exception before the
                // connection is established is a CONNECT with an unsupported protocol level, which gets CONNACK 0x01
                // ([MQTT-3.1.2-2]; the version of the client is not known, so in the 3.1.1 format); a wrong protocol name
                // is just closed.
                if (!State.Connected)
                {
                    if (Failure.Kind == DecodeErrorKind::UnacceptableProtocolLevel)
                        return End::refused("unacceptable protocol level",
                                            encodeConnack(ProtocolVersion::V311, ConnackCode::UnacceptableProtocolVersion));
                    return End::closed(Failure.Kind == DecodeErrorKind::UnsupportedProtocol ? "unsupported protocol"
                                                                                           : "invalid first packet");
                }
                switch (Failure.Kind)
                {
                case DecodeErrorKind::PacketTooLarge:
                    return End::closedWith("packet too large", DisconnectReason::PacketTooLarge);
                case DecodeErrorKind::Malformed:
                    return End::closedWith("malformed packet", DisconnectReason::MalformedPacket);
                case DecodeErrorKind::UnsupportedProtocol:
                case DecodeErrorKind::UnacceptableProtocolLevel:
                    return End::closedWith("unsupported protocol", DisconnectReason::ProtocolError);
                case DecodeErrorKind::ProtocolError:
                    break;
                }
                // the message is a string literal (see DecodeError)
                return End::closedWith(Failure.Message.empty() ? "protocol error" : Failure.Message.data(),
                                       DisconnectReason::ProtocolError);
            }

            // --- CONNECT ---

            /** The login check on the worker pool, bounded by the CONNECT deadline minus a margin. */
            awaitable<std::pair<std::optional<AuthOutcome>, std::optional<End>>> verify(const std::string &Username,
                                                                                       const WireBytes &Password)
            {
                auto Job = std::make_shared<AuthJob>();
                const Clock::time_point Limit = ConnectDeadline - AuthMargin;
                asio::post(Env->AuthExecutor,
                           [Auth = Env->Auth, Name = Username, Pw = Password, Limit, IoExecutor = Env->Core->executor(), Job,
                            Wake = std::weak_ptr<WakeSignal>(Main)]() mutable {
                               AuthOutcome Verdict = Auth->check(Name, Pw, Limit);
                               asio::post(IoExecutor, [Job, Wake, Verdict = std::move(Verdict)]() mutable {
                                   Job->Result = std::move(Verdict);
                                   Job->Done = true;
                                   if (auto Locked = Wake.lock())
                                       Locked->notify();
                               });
                           });
                for (;;)
                {
                    if (Job->Done)
                        co_return std::make_pair(std::optional<AuthOutcome>(std::move(Job->Result)), std::optional<End>());
                    if (Env->Stop->stopped())
                        co_return std::make_pair(std::optional<AuthOutcome>(), std::optional<End>(shuttingDown()));
                    if (Clock::now() >= Limit)
                        co_return std::make_pair(std::optional<AuthOutcome>(AuthOutcome::unavailable("login check timed out")),
                                                 std::optional<End>());
                    co_await Main->wait(Limit);
                }
            }

            /** Everything that ends the wait for the store before it completes. */
            awaitable<End> waitInterrupted()
            {
                for (;;)
                {
                    if (auto Ended = interrupted())
                        co_return std::move(*Ended);
                    if (Clock::now() >= ConnectDeadline)
                        co_return End::closed("CONNECT timeout");
                    co_await Main->wait(ConnectDeadline);
                }
            }

            /**
             * Waits until the store has made everything submitted so far durable. Returns an End if the connection has to
             * end first (the broker shuts down, the connection is kicked, or the CONNECT timeout runs out).
             */
            awaitable<std::optional<End>> waitForStore(ProtocolVersion Version)
            {
                const asio::any_io_executor Executor = Env->Core->executor();
                auto Result = co_await (asyncBarrier(*Env->Core->store(), Executor, asio::use_awaitable) || waitInterrupted());
                if (auto *Interrupted = std::get_if<End>(&Result))
                    co_return std::move(*Interrupted);
                if (std::get<BarrierResult>(Result) == BarrierResult::Durable)
                    co_return std::nullopt;
                // The store gave up. At shutdown that is the expected answer.
                if (Env->Core->isClosed())
                    co_return shuttingDown();
                co_return End::refused("session store unavailable",
                                       encodeConnack(Version, ConnackCode::serverUnavailable(Version)));
            }

            awaitable<std::optional<End>> handleConnect(Connect Request)
            {
                BrokerCore &Core = *Env->Core;
                const BrokerLimits &Limits = Core.limits();
                const ProtocolVersion Version = Request.Protocol;
                auto Refuse = [&](const char *Why, std::uint8_t Code) {
                    return std::optional<End>(End::refused(Why, encodeConnack(Version, Code)));
                };
                if (!protocolModeAllows(Core.protocol(), Version))
                    co_return Refuse("protocol version not enabled", ConnackCode::unsupportedProtocol(Version));
                std::optional<std::string> Assigned;
                if (Request.ClientId.empty())
                {
                    if (Version == ProtocolVersion::V5)
                    {
                        // MQTT 5, 3.1.3.2: the server assigns an identifier and tells the client in CONNACK
                        State.ClientId = generateClientId(ConnId);
                        Assigned = State.ClientId;
                    }
                    else if (Request.CleanSession)
                    {
                        // With clean session the broker makes up an id for its own bookkeeping; a 3.1.1 client has no way
                        // to be told about it.
                        State.ClientId = generateClientId(ConnId);
                    }
                    else
                    {
                        // 3.1.1, 3.1.3.1: an empty client id is only allowed with clean session = 1, otherwise the server
                        // answers CONNACK 0x02 (identifier rejected) and closes.
                        co_return Refuse("empty client id without clean session", ConnackCode::identifierRejected(Version));
                    }
                }
                else if (Request.ClientId.size() > MaxIdentityLen)
                {
                    // the client id is the key of the stored session: unbounded identifiers would bloat the database
                    co_return Refuse("client id too long", ConnackCode::identifierRejected(Version));
                }
                else
                    State.ClientId = Request.ClientId;
                if (Request.Username && Request.Username->size() > MaxIdentityLen)
                    co_return Refuse("user name too long", ConnackCode::badCredentials(Version));

                if (Env->Auth)
                {
                    // After the version and client id checks, before anything is accepted. Pipelined packets stay in the
                    // read buffer until the verdict is in.
                    if (!Request.Username || !Request.Password)
                    {
                        DT_LOG_WARN() << "CONNECT refused: no user name and password conn=" << ConnId
                                      << " client_id=" << quotedForLog(State.ClientId);
                        co_return Refuse("missing credentials", ConnackCode::badCredentials(Version));
                    }
                    const std::string &Username = *Request.Username;
                    // Throttling: too many failures of this user name / address, or too many checks running for the address
                    BeginResult Begin = Env->Throttle->begin(Username, State.PeerIp);
                    if (!Begin.ok())
                    {
                        if (Begin.Reason == Denied::Blocked)
                        {
                            DT_LOG_WARN() << "login refused: too many failed logins conn=" << ConnId
                                          << " username=" << quotedForLog(Username);
                            co_return Refuse("too many failed logins", ConnackCode::badCredentials(Version));
                        }
                        DT_LOG_WARN() << "login refused: too many pending checks conn=" << ConnId << " ip=" << State.PeerIp;
                        co_return Refuse("too many pending login checks", ConnackCode::serverUnavailable(Version));
                    }
                    auto [Verdict, Interrupted] = co_await verify(Username, *Request.Password);
                    if (Interrupted)
                        co_return Interrupted;
                    // the guard of the throttle lives until here
                    switch (Verdict->Result)
                    {
                    case AuthOutcome::Kind::Accepted:
                        Env->Throttle->recordSuccess(Username);
                        DT_LOG_INFO() << "login accepted conn=" << ConnId << " username=" << quotedForLog(Username);
                        break;
                    case AuthOutcome::Kind::Rejected:
                        Env->Throttle->recordFailure(Username, State.PeerIp);
                        DT_LOG_WARN() << "login rejected conn=" << ConnId << " username=" << quotedForLog(Username);
                        co_return Refuse("bad user name or password", ConnackCode::badCredentials(Version));
                    case AuthOutcome::Kind::Unavailable:
                        DT_LOG_WARN() << "login check unavailable conn=" << ConnId << " username=" << quotedForLog(Username)
                                      << " reason=" << quotedForLog(Verdict->Message);
                        co_return Refuse("authentication unavailable", ConnackCode::serverUnavailable(Version));
                    }
                }

                // Effective Session Expiry Interval: MQTT 5 asks for it, 3.1.1 only distinguishes clean session (ends with
                // the connection) from the rest (as long as the broker allows).
                std::uint32_t ExpirySeconds = 0;
                if (Version == ProtocolVersion::V311)
                    ExpirySeconds = Request.CleanSession ? 0 : Limits.SessionExpiryMaxSeconds;
                else
                    ExpirySeconds = std::min(Request.SessionExpiry, Limits.SessionExpiryMaxSeconds);
                std::optional<std::uint32_t> AnnouncedExpiry;
                if (Version == ProtocolVersion::V5 && ExpirySeconds != Request.SessionExpiry)
                    AnnouncedExpiry = ExpirySeconds;

                AttachRequest Attach;
                Attach.ClientId = State.ClientId;
                if (Request.Username)
                    Attach.Username = std::string_view(*Request.Username);
                Attach.Clean = Request.CleanSession;
                Attach.Version = Version;
                Attach.ExpirySeconds = ExpirySeconds;
                Attach.ReceiveMaximum = Request.ReceiveMaximum;
                Attach.MaximumPacketSize = Request.MaximumPacketSize;
                Attach.ConnId = ConnId;
                Attach.Out = Out;
                AttachResult Attached = Core.attach(std::move(Attach));
                if (!Attached.ok())
                {
                    if (*Attached.Error == AttachError::IdentifierRejected)
                    {
                        DT_LOG_WARN() << "CONNECT refused: the client identifier belongs to another user conn=" << ConnId
                                      << " client_id=" << quotedForLog(State.ClientId);
                        co_return Refuse("client identifier belongs to another user", ConnackCode::identifierRejected(Version));
                    }
                    DT_LOG_WARN() << "CONNECT refused: too many persistent sessions conn=" << ConnId
                                  << " client_id=" << quotedForLog(State.ClientId);
                    co_return Refuse("too many persistent sessions", ConnackCode::quotaExceeded(Version));
                }
                State.Session = Attached.Value->Session;
                const bool SessionPresent = Attached.Value->SessionPresent;
                DT_LOG_INFO() << "CONNECT conn=" << ConnId << " session=" << State.Session->Id
                              << " client_id=" << quotedForLog(State.ClientId) << " keep_alive=" << Request.KeepAlive
                              << " protocol=" << (Version == ProtocolVersion::V5 ? "5" : "3.1.1")
                              << " session_present=" << SessionPresent << " expiry_s=" << ExpirySeconds;
                if (Attached.Value->Submitted && Core.store())
                {
                    // the CONNACK promises that the session exists durably
                    if (auto Ended = co_await waitForStore(Version))
                        co_return Ended;
                }
                State.Connected = true;
                State.Version = Version;
                if (Request.KeepAlive > 0)
                    State.KeepAlive = std::chrono::milliseconds(static_cast<std::int64_t>(Request.KeepAlive) * 1500);
                Out->setVersion(Version);
                ConnackAccepted Info;
                Info.SessionPresent = SessionPresent;
                Info.MaxPacketSize = Limits.MaxPacketSize;
                Info.ReceiveMaximum = Limits.ReceiveMaximum;
                Info.SessionExpiry = AnnouncedExpiry;
                if (Assigned)
                    Info.AssignedClientId = std::string_view(*Assigned);
                if (!Out->sendControl(encodeConnackAccepted(Version, Info)))
                    co_return End::abandoned(QueueFull);
                // the CONNACK is queued before the first PUBLISH can be
                if (!State.Session->start(ConnId))
                    co_return End::closedWith("session taken over", DisconnectReason::SessionTakenOver);
                co_return std::nullopt;
            }

            // --- the other packets ---

            /** Sends an acknowledgement through SessionOut::sendOrdered; an End if the connection has to end. */
            std::optional<End> ack(bool Durable, WireBytes Packet)
            {
                if (Out->sendOrdered(Env->Core->store().get(), Durable, std::move(Packet)))
                    return std::nullopt;
                return End::abandoned(QueueFull);
            }

            std::optional<End> handlePacket(Packet Incoming)
            {
                BrokerCore &Core = *Env->Core;
                const BrokerLimits &Limits = Core.limits();
                if (!State.Connected || !State.Session)
                {
                    // CONNECT is handled by handleConnect; whatever else comes first is a protocol violation.
                    return End::closed("first packet is not CONNECT");
                }
                if (Out->kicked())
                {
                    // taken over (or too slow): nothing the client sends may touch the session any more
                    return kickEnd();
                }
                const std::shared_ptr<ClientSession> Session = State.Session;
                const ProtocolVersion Version = State.Version;
                const bool V5 = Version == ProtocolVersion::V5;
                auto TakenOver = [] { return End::closedWith("session taken over", DisconnectReason::SessionTakenOver); };

                if (std::holds_alternative<Connect>(Incoming))
                    return End::closedWith("second CONNECT", DisconnectReason::ProtocolError);
                if (std::holds_alternative<PingReq>(Incoming))
                {
                    if (!Out->sendControl(encodePingresp()))
                        return End::abandoned(QueueFull);
                    return std::nullopt;
                }
                if (auto *Sub = std::get_if<Subscribe>(&Incoming))
                {
                    SubscribeOutcome Outcome = Core.subscribe(*Session, ConnId, Version, Sub->Entries);
                    if (Outcome.TakenOver)
                        return TakenOver();
                    return ack(Outcome.Durable, encodeSuback(Version, Sub->PacketId, Outcome.ReasonCodes));
                }
                if (auto *Unsub = std::get_if<Unsubscribe>(&Incoming))
                {
                    UnsubscribeOutcome Outcome = Core.unsubscribe(*Session, ConnId, Unsub->Filters);
                    if (Outcome.TakenOver)
                        return TakenOver();
                    return ack(Outcome.Durable, encodeUnsuback(Version, Unsub->PacketId, Outcome.ReasonCodes));
                }
                if (auto *Pub = std::get_if<Publish>(&Incoming))
                    return handlePublish(*Pub, Session, V5, Limits);
                if (auto *Ack = std::get_if<PubAck>(&Incoming))
                {
                    Session->onPuback(ConnId, Ack->PacketId);
                    return std::nullopt;
                }
                if (auto *Rec = std::get_if<PubRec>(&Incoming))
                {
                    const PubrecAction Action = Session->onPubrec(ConnId, Rec->PacketId, Rec->Reason);
                    if (Action.Action == PubrecAction::Kind::Release)
                        return ack(Action.Durable, encodePubrel(Version, Rec->PacketId, Action.Reason));
                    return std::nullopt;
                }
                if (auto *Rel = std::get_if<PubRel>(&Incoming))
                {
                    const InboundRelease Released = Session->inboundRelease(ConnId, Rel->PacketId);
                    const std::uint8_t Reason = V5 && !Released.Known ? PubackReason::PacketIdentifierNotFound : 0;
                    return ack(Released.Submitted, encodePubcomp(Version, Rel->PacketId, Reason));
                }
                if (auto *Comp = std::get_if<PubComp>(&Incoming))
                {
                    Session->onPubcomp(ConnId, Comp->PacketId);
                    return std::nullopt;
                }
                if (auto *Bye = std::get_if<Disconnect>(&Incoming))
                {
                    if (V5 && Bye->SessionExpiry)
                    {
                        if (!Session->applyDisconnectExpiry(ConnId, *Bye->SessionExpiry, Limits.SessionExpiryMaxSeconds))
                        {
                            // MQTT 3.14.2.2.2: a session that ends with its connection cannot get an expiry
                            return End::closedWith("session expiry raised from 0", DisconnectReason::ProtocolError);
                        }
                    }
                    return End::closed("client disconnect");
                }
                return std::nullopt; // Unused
            }

            std::optional<End> handlePublish(Publish &Pub, const std::shared_ptr<ClientSession> &Session, bool V5,
                                             const BrokerLimits &Limits)
            {
                BrokerCore &Core = *Env->Core;
                const ProtocolVersion Version = State.Version;
                // the arrival time of the message: stamped before validation and before any queueing
                const std::int64_t ReceivedAtMs = nowUnixMs();
                if (!isValidTopicName(Pub.Topic))
                    return End::closedWith("invalid topic name", DisconnectReason::TopicNameInvalid);
                const bool Within = topicWithinLimits(Pub.Topic, Limits);
                DT_LOG_DEBUG() << "PUBLISH conn=" << ConnId << " topic=" << quotedForLog(Pub.Topic)
                               << " payload_bytes=" << Pub.Payload.size() << " qos=" << int(qosBits(Pub.Qos));
                auto MakeMessage = [&] {
                    Message Item;
                    Item.MessageOrigin = Origin::Client;
                    Item.Topic = makeTopic(Pub.Topic);
                    Item.Payload = Bytes(std::move(Pub.Payload));
                    Item.ReceivedAtMs = ReceivedAtMs;
                    return Item;
                };
                const QoS Qos = Pub.Qos;
                if (Qos == QoS::AtMostOnce)
                {
                    if (!Within)
                    {
                        DT_LOG_DEBUG() << "PUBLISH dropped: topic exceeds limits conn=" << ConnId;
                        return std::nullopt;
                    }
                    Core.dispatch(MakeMessage(), Session->Id, Qos);
                    return std::nullopt;
                }
                if (!Pub.PacketId)
                    return End::closedWith("QoS above 0 without packet identifier", DisconnectReason::ProtocolError);
                const std::uint16_t PacketId = *Pub.PacketId;
                if (Qos == QoS::AtLeastOnce)
                {
                    if (!Within)
                    {
                        // MQTT 5 can tell the client; 3.1.1 acknowledges the message it will never see
                        DT_LOG_DEBUG() << "PUBLISH not delivered: topic exceeds limits conn=" << ConnId;
                        return ack(false, encodePuback(Version, PacketId, V5 ? PubackReason::QuotaExceeded : 0));
                    }
                    const bool Queued = Core.dispatch(MakeMessage(), Session->Id, Qos);
                    return ack(Queued, encodePuback(Version, PacketId, 0));
                }
                // QoS 2. MQTT 5: the client may not have more of these in flight than announced
                std::optional<std::size_t> MaxAwaiting;
                if (V5)
                    MaxAwaiting = Limits.ReceiveMaximum;
                if (V5 && !Within)
                {
                    // no state: the client may forget the identifier
                    DT_LOG_DEBUG() << "PUBLISH not delivered: topic exceeds limits conn=" << ConnId;
                    return ack(false, encodePubrec(Version, PacketId, PubackReason::QuotaExceeded));
                }
                // the identifier is remembered by the check itself, before the dispatch
                switch (Session->inboundBegin(ConnId, PacketId, MaxAwaiting))
                {
                case Inbound::Stale:
                    return End::closedWith("session taken over", DisconnectReason::SessionTakenOver);
                case Inbound::Exceeded:
                    return End::closedWith("receive maximum exceeded", DisconnectReason::ReceiveMaximumExceeded);
                case Inbound::Duplicate:
                    return ack(false, encodePubrec(Version, PacketId, 0));
                case Inbound::New:
                    break;
                }
                // 3.1.1 acknowledges a message it will never deliver and remembers its id
                const bool Queued = Within && Core.dispatch(MakeMessage(), Session->Id, Qos);
                if (!Within)
                    DT_LOG_DEBUG() << "PUBLISH not delivered: topic exceeds limits conn=" << ConnId;
                // after the delivery, so a stored identifier implies a stored message
                const bool Recorded = Session->inboundPersist(PacketId);
                return ack(Queued || Recorded, encodePubrec(Version, PacketId, 0));
            }

            Stream Socket;
            tcp::endpoint Peer;
            std::shared_ptr<const ConnectionEnv> Env;
            std::optional<ConnectionPermit> Permit;
            Clock::time_point ConnectDeadline;
            /** Wakes the connection coroutine (shared with the sink, which only wakes). */
            std::shared_ptr<WakeSignal> Main;
            std::shared_ptr<WriterQueue> Queue;
            /** Wakes the read pump when the receive buffer has room again. */
            WakeSignal Space;
            std::uint64_t ConnId;
            std::shared_ptr<SessionOut> Out;
            ByteBuffer Buffer;
            std::optional<Clock::time_point> Deadline;
            struct State State;
            bool ReadEnded = false;
            bool ReadFailed = false;
            bool WriterFinished = false;
            /** The connection is over: the read pump drops what arrives. */
            bool Ending = false;
            std::optional<AliveCounter::Token> AliveToken;
        };

        /** Ends with 0 if the broker stops, 1 at the deadline. */
        awaitable<int> waitStopOrDeadline(std::shared_ptr<WakeSignal> Wake, std::shared_ptr<StopSignal> Stop, Clock::time_point Deadline)
        {
            for (;;)
            {
                if (Stop->stopped())
                    co_return 0;
                if (Clock::now() >= Deadline)
                    co_return 1;
                co_await Wake->wait(Deadline);
            }
        }
    }

    awaitable<void> serveConnection(tcp::socket Socket, tcp::endpoint Peer, std::shared_ptr<const ConnectionEnv> Env,
                                    ConnectionPermit Permit, Clock::time_point ConnectDeadline)
    {
        try
        {
            AliveCounter::Token Alive(Env->Alive);
            if (!Env->Tls)
            {
                auto Conn = std::make_shared<Connection<tcp::socket>>(std::move(Socket), Peer, Env, std::move(Permit),
                                                                       ConnectDeadline);
                co_await Connection<tcp::socket>::run(Conn);
                co_return;
            }
            // The handshake runs here, in the task of the connection, not in the accept loop. The permit stays with
            // this task, so a failed handshake releases the slot.
            using Tls = asio::ssl::stream<tcp::socket>;
            Tls Secure(std::move(Socket), Env->Tls->context());
            const auto Executor = co_await asio::this_coro::executor;
            auto Wake = std::make_shared<WakeSignal>(Executor);
            const std::uint64_t Key = Env->Core->nextConnId();
            Env->Stop->add(Key, [Wake] { Wake->notify(); });
            boost::system::error_code Ec;
            auto Result = co_await (Secure.async_handshake(asio::ssl::stream_base::server,
                                                           asio::redirect_error(asio::use_awaitable, Ec)) ||
                                    waitStopOrDeadline(Wake, Env->Stop, ConnectDeadline));
            Env->Stop->remove(Key);
            boost::system::error_code Unused;
            if (Result.index() == 1)
            {
                if (std::get<1>(Result) == 1)
                    DT_LOG_DEBUG() << "TLS handshake failed: handshake timeout peer=" << Peer;
                Secure.lowest_layer().close(Unused);
                co_return;
            }
            if (Ec)
            {
                DT_LOG_DEBUG() << "TLS handshake failed: " << Ec.message() << " peer=" << Peer;
                Secure.lowest_layer().close(Unused);
                co_return;
            }
            auto Conn = std::make_shared<Connection<Tls>>(std::move(Secure), Peer, Env, std::move(Permit), ConnectDeadline);
            co_await Connection<Tls>::run(Conn);
        }
        catch (const std::exception &Failure)
        {
            DT_LOG_WARN() << "connection ended by an exception: " << Failure.what();
        }
        catch (...)
        {
            DT_LOG_WARN() << "connection ended by an unknown exception";
        }
    }
}
