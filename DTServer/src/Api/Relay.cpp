#include "Api/Relay.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <exception>
#include <future>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/cancel_after.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>

#include <openssl/crypto.h>

#include "Api/ApiError.h"
#include "Api/Docs.h"
#include "Api/RequestHead.h"
#include "Logging/Log.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace asio = boost::asio;
    using asio::awaitable;
    using tcp = asio::ip::tcp;
    using Clock = std::chrono::steady_clock;

    namespace
    {
        /** Size of the one I/O buffer of a connection (client reads, answer relay). */
        constexpr std::size_t IO_CHUNK = 16 * 1024;
        /** Largest head of an answer of the HTTP server (the answers of the router have a few hundred bytes). */
        constexpr std::size_t RESPONSE_HEAD_LIMIT = 16 * 1024;
        /** Answers with a Content-Length up to this are read completely into memory before the client gets a byte. */
        constexpr std::size_t SMALL_ANSWER_LIMIT = 64 * 1024;
        /**
         * Most bytes handed to the client socket by one write: the unit of progress for `WriteStallTimeout`. Small on purpose: on
         * Windows (IOCP) an overlapped send can complete only when the system has taken the WHOLE buffer, so with a full send
         * buffer a write of N bytes could be progress only after N bytes were read by the client; 16 KiB makes the
         * minimum speed of a client 16 KiB / `WriteStallTimeout` (about 1.6 kB/s with the default 10 s).
         */
        constexpr std::size_t WRITE_CHUNK = 16 * 1024;
        /** The warning about long answers refused because of a cap is logged at most this often (like the failed accepts). */
        constexpr std::chrono::seconds CAP_LOG_INTERVAL{10};

        /** The address as the HTTP server and the throttle see it: IPv4-mapped IPv6 as IPv4, no scope id. */
        std::string addressText(const asio::ip::address &Address)
        {
            if (Address.is_v6())
            {
                asio::ip::address_v6 V6 = Address.to_v6();
                if (V6.is_v4_mapped())
                    return asio::ip::make_address_v4(asio::ip::v4_mapped, V6).to_string();
                V6.scope_id(0);
                return V6.to_string();
            }
            return Address.to_string();
        }

        /** The end of the head (behind CRLFCRLF), searching from `From`: callers resume at `oldSize - 3`, never from byte 0. */
        std::size_t findHeadEnd(const std::string &Buffer, std::size_t From = 0)
        {
            const std::size_t At = Buffer.find("\r\n\r\n", From);
            return At == std::string::npos ? At : At + 4;
        }

        /** Where the search for the terminator resumes after bytes were appended to a buffer that had `OldSize` bytes. */
        std::size_t resumeAt(std::size_t OldSize)
        {
            return OldSize >= 3 ? OldSize - 3 : 0;
        }

        /** How long a call to the I/O thread (post and wait) and the end of the connection tasks may take at most. */
        constexpr std::chrono::milliseconds CALL_LIMIT{500};
        constexpr std::chrono::milliseconds CLOSE_LIMIT{500};

        /**
         * One persistent connection to the HTTP server. Its socket is closed ABORTIVELY (SO_LINGER on, 0: an RST, no FIN): a
         * connection that the relay closes first would otherwise sit in TIME_WAIT on the relay's ephemeral port for minutes,
         * and a few hundred client connections per second would use up the ports of the whole machine.
         */
        struct BackendConn
        {
            /**
             * Where the connection is in the pool (Relay.h, "the pool"): `Limited` - connecting, or carrying a request that waits
             * for the HEAD of its answer (these, and only these, count against `BackendPoolSize`); `Body` - the head is here and
             * the body is being copied to a client (not limited: a slow client must not pin the pool; only while the caps of body
             * copies allow it, else the request is refused); `Idle` - in the idle list.
             */
            enum class State
            {
                Limited,
                Body,
                Idle
            };

            explicit BackendConn(asio::io_context &Io) : Socket(Io) {}
            tcp::socket Socket;
            State Where = State::Limited;
            /** It has carried a complete answer (a failure on it may be a close by the HTTP server while it was idle). */
            bool Used = false;
            /** In `Body` and counted for the client address `CopyKey` (the per-address cap of body copies). */
            bool CopyCounted = false;
            std::string CopyKey;
        };

        /** True if nothing is pending on the idle connection: no data, no FIN, no error (a peek that would block). */
        bool quiet(tcp::socket &Socket)
        {
            char Byte = 0;
            boost::system::error_code Ec;
            Socket.receive(asio::buffer(&Byte, 1), tcp::socket::message_peek, Ec);
            return Ec == asio::error::would_block || Ec == asio::error::try_again;
        }
    }

    std::string clientAddressKey(const asio::ip::address &Address)
    {
        if (Address.is_v6())
        {
            const asio::ip::address_v6 V6 = Address.to_v6();
            if (!V6.is_v4_mapped())
            {
                auto Bytes = V6.to_bytes();
                std::fill(Bytes.begin() + 8, Bytes.end(), static_cast<unsigned char>(0)); // the /64 prefix; no scope id
                return asio::ip::address_v6(Bytes).to_string() + "/64";
            }
        }
        return addressText(Address);
    }

    struct Relay::Impl
    {
        class Session;

        explicit Impl(RelayOptions O) : Opt(std::move(O)) {}

        RelayOptions Opt;
        RelayCounters Counters;
        std::mutex Mutex;
        std::condition_variable Changed;
        asio::io_context Io{1};
        std::unique_ptr<tcp::acceptor> Acceptor;
        tcp::endpoint Local;
        std::uint16_t BackendPort = 0;
        std::thread Thread;
        /** Keeps the I/O thread running while there is nothing to do (the listener closed, no connection): it still has to run what stopAccepting() and stop() post. */
        std::optional<asio::executor_work_guard<asio::io_context::executor_type>> Work;
        bool Stopped = false;
        // I/O thread only (the owner thread before start() and after the join)
        std::unordered_set<std::shared_ptr<Session>> Sessions;
        std::unordered_map<std::string, std::size_t> PerIp;
        bool Draining = false;
        /**
         * The pool of persistent connections to the HTTP server (see Relay.h). `PoolBusy` counts the LIMITED connections
         * (connecting, or waiting for the head of an answer) plus the slots that were handed to waiters; it never exceeds
         * `PoolLimit`. Idle connections and connections in the body copy are not in it. Invariant: `IdleConns.size() + PoolBusy
         * <= PoolLimit`, so that the connections of the relay are at most the pool plus the clients that are in a body copy.
         * A slot is only held until the head of an answer is here (then it is freed, or the request is refused).
         */
        std::vector<std::unique_ptr<BackendConn>> IdleConns;
        std::size_t PoolBusy = 0;
        std::size_t PoolLimit = 1;
        std::size_t MaxWaiting = 256;
        /** Body copies (outside the pool limit) per client address key (clientAddressKey()); only kept while the per-address cap is on. */
        std::unordered_map<std::string, std::size_t> CopiesPerIp;
        /** Time of the last log line about a failed accept (they are rate-limited), and the failures since. */
        Clock::time_point LastAcceptErrorLog{};
        std::size_t AcceptErrorsSuppressed = 0;
        /** Time of the last warning about long answers refused because of a cap (rate-limited), and the refusals since, by cap. */
        Clock::time_point LastCapLog{};
        std::size_t RefusedByGlobalCap = 0;
        std::size_t RefusedByAddressCap = 0;
        /**
         * A request that waits for a connection. The waker does not just wake it: it GIVES it the freed connection (`Handed`) or
         * the freed slot (`SlotGranted`) before the waiter runs, so that nobody can take it in between, and the waiter's turn
         * (first come, first served) is not lost.
         */
        struct Waiter
        {
            Waiter(asio::io_context &Io, Clock::time_point TheDeadline) : Timer(Io), Deadline(TheDeadline) {}
            asio::steady_timer Timer;
            const Clock::time_point Deadline;
            /** Taken off `Waiters` by a waker (given something, or found expired). */
            bool Notified = false;
            bool SlotGranted = false;
            std::unique_ptr<BackendConn> Handed;
        };
        std::list<Waiter *> Waiters;

        /** The first waiter whose time has not run out (those that ran out are woken: they end with 504 on their own); null if none. */
        Waiter *takeWaiter()
        {
            while (!Waiters.empty())
            {
                Waiter *W = Waiters.front();
                Waiters.pop_front();
                W->Notified = true;
                if (W->Deadline <= Clock::now())
                {
                    W->Timer.cancel();
                    continue; // a healthy connection or slot is not spent on a request that has already run out of time
                }
                return W;
            }
            return nullptr;
        }

        /** The gauges of the pool for the counters (call after every change of `PoolBusy`, `IdleConns` or `Waiters`). */
        void publishGauges()
        {
            Counters.BackendLimited = PoolBusy;
            Counters.BackendIdle = IdleConns.size();
            Counters.BackendWaiting = Waiters.size();
        }

        /** A limited slot is free again: the first waiter gets it, else it is free for anyone. */
        void slotFreed()
        {
            if (Waiter *W = takeWaiter())
            {
                W->SlotGranted = true; // `PoolBusy` stays: the slot changes its owner
                W->Timer.cancel();
                publishGauges();
                return;
            }
            --PoolBusy;
            publishGauges();
        }

        /** A limited connection that carried a complete, cleanly framed answer, nothing pending: to the first waiter, else idle. */
        void connectionFreed(std::unique_ptr<BackendConn> Conn)
        {
            Conn->Used = true;
            if (Waiter *W = takeWaiter())
            {
                W->Handed = std::move(Conn); // stays limited, `PoolBusy` stays
                W->Timer.cancel();
                publishGauges();
                return;
            }
            --PoolBusy;
            Conn->Where = BackendConn::State::Idle;
            IdleConns.push_back(std::move(Conn)); // (reserved in bind(): cannot throw)
            publishGauges();
        }

        /** Which cap forbids a body copy (or none). */
        enum class CopyCap
        {
            None,
            Global,
            PerAddress
        };

        /**
         * May the long answer of a client with the address key `Key` leave the limited set (get a body copy outside the pool
         * limit)? Not beyond `MaxBodyCopies`, and (not behind a proxy) not beyond `MaxBodyCopiesPerIp` of one address.
         */
        CopyCap bodyCopyCap(const std::string &Key) const
        {
            if (Counters.BackendBodyCopy.load() >= Opt.MaxBodyCopies)
                return CopyCap::Global;
            if (!Opt.BehindProxy && Opt.MaxBodyCopiesPerIp != 0)
            {
                const auto It = CopiesPerIp.find(Key);
                if (It != CopiesPerIp.end() && It->second >= Opt.MaxBodyCopiesPerIp)
                    return CopyCap::PerAddress;
            }
            return CopyCap::None;
        }

        /**
         * Counts a long answer refused because of `Cap` and warns the operator, at most once per CAP_LOG_INTERVAL: the number of
         * refusals since the last line, by cap. Like every other log line of the relay it names no client address.
         */
        void noteCapRefusal(CopyCap Cap) noexcept
        {
            ++(Cap == CopyCap::Global ? RefusedByGlobalCap : RefusedByAddressCap);
            try
            {
                const auto Now = Clock::now();
                if (LastCapLog != Clock::time_point{} && Now - LastCapLog < CAP_LOG_INTERVAL)
                    return;
                LastCapLog = Now;
                DT_LOG_WARN() << "REST API relay: long answers were refused with 503 because of a cap on body copies since the last "
                                 "message: "
                              << RefusedByGlobalCap << " by the global cap (MaxBodyCopies " << Opt.MaxBodyCopies << "), "
                              << RefusedByAddressCap << " by the per-address cap (MaxBodyCopiesPerIp " << Opt.MaxBodyCopiesPerIp << ")";
                RefusedByGlobalCap = 0;
                RefusedByAddressCap = 0;
            }
            catch (...)
            {
            }
        }

        void publishCopyAddresses() { Counters.BackendBodyCopyAddresses = CopiesPerIp.size(); }

        /**
         * The head of the answer is here and the body is long: if `bodyCopyCap()` allows it the connection leaves the limited
         * set (its slot is freed) and is used on by its session as a body copy (true). Else nothing changes (false): the caller
         * refuses the request (the connection is discarded, the answer is not streamed) and the refusal is counted and logged.
         */
        bool leaveLimited(BackendConn &Conn, const std::string &Key)
        {
            if (const CopyCap Cap = bodyCopyCap(Key); Cap != CopyCap::None)
            {
                ++Counters.BackendBodyCopyRefused;
                noteCapRefusal(Cap);
                return false;
            }
            if (!Opt.BehindProxy && Opt.MaxBodyCopiesPerIp != 0)
            {
                Conn.CopyKey = Key; // (these two can throw: nothing has changed yet)
                ++CopiesPerIp[Key];
                Conn.CopyCounted = true;
                publishCopyAddresses();
            }
            Conn.Where = BackendConn::State::Body;
            ++Counters.BackendBodyCopy;
            slotFreed();
            return true;
        }

        /** A connection leaves the body copy (to idle or closed): its address is not counted any more. */
        void copyEnded(BackendConn &Conn)
        {
            if (!Conn.CopyCounted)
                return;
            Conn.CopyCounted = false;
            const auto It = CopiesPerIp.find(Conn.CopyKey);
            if (It != CopiesPerIp.end() && --It->second == 0)
                CopiesPerIp.erase(It);
            publishCopyAddresses();
        }

        /** The body of a long answer was relayed cleanly (and nothing is pending): the body copy (outside the limit) goes idle if the pool has room, else it is closed. */
        void bodyFinished(std::unique_ptr<BackendConn> Conn)
        {
            if (IdleConns.size() + PoolBusy >= PoolLimit)
            {
                discardBackend(std::move(Conn));
                return;
            }
            --Counters.BackendBodyCopy;
            copyEnded(*Conn);
            Conn->Used = true;
            Conn->Where = BackendConn::State::Idle;
            IdleConns.push_back(std::move(Conn));
            publishGauges();
        }

        /**
         * Closes a limited connection abortively but KEEPS its slot (the caller continues with a new connection in it: the retry
         * of a request, a handed connection that is no longer quiet). The slot is still counted in `PoolBusy`.
         */
        void closeKeepingSlot(std::unique_ptr<BackendConn> &Conn)
        {
            boost::system::error_code Ignored;
            Conn->Socket.close(Ignored);
            Conn.reset();
            --Counters.BackendOpen;
            ++Counters.BackendConnectionsDiscarded;
        }

        /** Closes a backend connection abortively and gives its slot (if it had one) on (`Counted`: a connection that was opened, not a failed connect). */
        void discardBackend(std::unique_ptr<BackendConn> Conn, bool Counted = true)
        {
            if (!Conn)
                return;
            boost::system::error_code Ignored;
            Conn->Socket.close(Ignored);
            const BackendConn::State Where = Conn->Where;
            if (Where == BackendConn::State::Body)
                copyEnded(*Conn);
            Conn.reset();
            --Counters.BackendOpen;
            if (Where == BackendConn::State::Body)
                --Counters.BackendBodyCopy;
            if (Counted)
                ++Counters.BackendConnectionsDiscarded;
            if (Where == BackendConn::State::Limited)
                slotFreed();
        }

        /** A new connection was created (counted open, peak noted). */
        void noteOpened()
        {
            const std::size_t Now = ++Counters.BackendOpen;
            std::size_t Peak = Counters.BackendOpenPeak.load();
            while (Now > Peak && !Counters.BackendOpenPeak.compare_exchange_weak(Peak, Now))
            {
            }
        }

        void closeIdle()
        {
            for (auto &Conn : IdleConns)
                discardBackend(std::move(Conn));
            IdleConns.clear();
            publishGauges();
        }

        void notifyChanged()
        {
            {
                std::lock_guard Lock(Mutex);
            }
            Changed.notify_all();
        }

        void noteBuffered(std::size_t Bytes)
        {
            std::size_t Peak = Counters.PeakBufferedBytes.load();
            while (Bytes > Peak && !Counters.PeakBufferedBytes.compare_exchange_weak(Peak, Bytes))
            {
            }
        }

        /** Runs `Fn` on the I/O thread and waits for it (a bounded wait); without a running thread it runs here. */
        template <typename Function>
        bool runOnIo(Function Fn)
        {
            if (!Thread.joinable())
            {
                Fn();
                return true;
            }
            auto Done = std::make_shared<std::promise<void>>();
            auto Finished = Done->get_future();
            asio::post(Io, [Fn = std::move(Fn), Done]() mutable {
                Fn();
                Done->set_value();
            });
            return Finished.wait_for(CALL_LIMIT) == std::future_status::ready;
        }

        void closeAcceptor()
        {
            if (Acceptor && Acceptor->is_open())
            {
                boost::system::error_code Ignored;
                Acceptor->close(Ignored);
            }
        }

        awaitable<void> acceptLoop();
        void accepted(tcp::socket Socket);
        /** Logs a failed accept or a connection that could not be set up, at most once per 10 s (with the number suppressed). */
        void logAcceptFailure(const char *What, const char *Detail) noexcept;
        void sessionEnded(const std::shared_ptr<Session> &S);
        void drain();
    };

    // ---- one client connection ----------------------------------------------------------------------------------------

    class Relay::Impl::Session
    {
    public:
        Session(Impl &Owner, tcp::socket ClientSocket, std::string PeerText, std::string Key)
            : R(Owner), Client(std::move(ClientSocket)), Peer(std::move(PeerText)), IpKey(std::move(Key)), Buffer(IO_CHUNK)
        {
        }

        static awaitable<void> run(std::shared_ptr<Session> Self)
        {
            try
            {
                co_await Self->serve();
            }
            catch (const std::exception &Error)
            {
                DT_LOG_ERROR() << "REST API relay: connection task ended by an exception: " << Error.what();
            }
            catch (...)
            {
                DT_LOG_ERROR() << "REST API relay: connection task ended by an unknown exception";
            }
            Self->setBusy(false);
            Self->closeSockets();
            Self->R.discardBackend(std::move(Self->Conn)); // (a connection that is still borrowed ends with the client)
            Self->R.sessionEnded(Self);
        }

        /** The relay stops: closes both sockets, which ends every pending operation of the connection. */
        void forceClose()
        {
            Forced = true;
            closeSockets();
        }

        void closeIfIdle()
        {
            if (!InRequest)
                forceClose();
        }

        const std::string &ipKey() const { return IpKey; }

    private:
        enum class HeadRead
        {
            Ok,
            Gone,
            IdleTimeout,
            RequestTimeout,
            TooLarge
        };

        /** What happens to the connection after a request. */
        enum class Next
        {
            KeepOpen,
            /** Close after telling the client (FIN, then drain for `ClosingLinger`). */
            CloseGraceful,
            Drop
        };

        void closeSockets()
        {
            boost::system::error_code Ignored;
            Client.close(Ignored);
            if (Conn)
                Conn->Socket.close(Ignored);
            if (WaitTimer)
                WaitTimer->cancel(); // a request that waits for a backend connection
        }

        void setBusy(bool Value)
        {
            if (Value == InRequest)
                return;
            InRequest = Value;
            if (Value)
                ++R.Counters.Busy;
            else
                --R.Counters.Busy;
            R.notifyChanged();
        }

        void noteBuffered(std::size_t Extra) { R.noteBuffered(In.size() + Response.size() + Extra); }

        static Clock::duration remaining(Clock::time_point Deadline)
        {
            return Deadline - Clock::now();
        }

        awaitable<void> serve()
        {
            for (;;)
            {
                std::string Raw;
                switch (co_await readHead(Raw))
                {
                case HeadRead::Gone:
                    co_return;
                case HeadRead::IdleTimeout:
                    ++R.Counters.ClosedIdle;
                    co_return;
                case HeadRead::RequestTimeout:
                    ++R.Counters.ClosedRequestTimeout;
                    co_return;
                case HeadRead::TooLarge:
                    co_await refuse(HeadError{431, "request header too large", HeadFault::TooLarge});
                    co_return;
                case HeadRead::Ok:
                    break;
                }
                HeadResult Parsed = parseRequestHead(Raw);
                if (!Parsed.Head)
                {
                    co_await refuse(Parsed.Error);
                    co_return;
                }
                // (no check for a shutdown here: between the end of readHead() and the busy flag there is no suspension point,
                // and drain() closes every connection that is not serving a request, so a head can never complete after it;
                // a request that is already running is finished, see below)
                setBusy(true);
                const Next After = co_await forward(*Parsed.Head);
                setBusy(false);
                if (After == Next::Drop || Forced)
                    co_return;
                if (After == Next::CloseGraceful || R.Draining)
                {
                    co_await lingerClose();
                    co_return;
                }
            }
        }

        // ---- the request head ---------------------------------------------------------------------------------------

        /** Reads one request head into `Head` (bytes behind it stay in `In`). Only reads while the head is incomplete. */
        awaitable<HeadRead> readHead(std::string &Head)
        {
            bool Started = !In.empty(); // a pipelined request that is already here: its clock starts now
            Clock::time_point Deadline = Clock::now() + (Started ? R.Opt.RequestTimeout : R.Opt.IdleTimeout);
            std::size_t ScanFrom = 0; // bytes before it are known to hold no terminator (no rescan from byte 0 on every read)
            for (;;)
            {
                const std::size_t End = findHeadEnd(In, ScanFrom);
                if (End != std::string::npos)
                {
                    if (End > REQUEST_HEAD_LIMIT)
                        co_return HeadRead::TooLarge;
                    Head.assign(In, 0, End);
                    In.erase(0, End);
                    if (In.empty())
                        std::string().swap(In);
                    co_return HeadRead::Ok;
                }
                if (In.size() >= REQUEST_HEAD_LIMIT)
                    co_return HeadRead::TooLarge;
                const auto Left = remaining(Deadline);
                if (Left <= Clock::duration::zero())
                    co_return Started ? HeadRead::RequestTimeout : HeadRead::IdleTimeout;
                boost::system::error_code Ec;
                const std::size_t N = co_await Client.async_read_some(
                    asio::buffer(Buffer.data(), Buffer.size()), asio::cancel_after(Left, asio::redirect_error(asio::use_awaitable, Ec)));
                if (Ec)
                {
                    if (Ec == asio::error::operation_aborted && !Forced)
                        co_return Started ? HeadRead::RequestTimeout : HeadRead::IdleTimeout;
                    co_return HeadRead::Gone;
                }
                if (!Started)
                {
                    Started = true;
                    Deadline = Clock::now() + R.Opt.RequestTimeout; // the request clock runs from its first byte
                }
                ScanFrom = resumeAt(In.size());
                In.append(Buffer.data(), N);
                noteBuffered(Buffer.size());
            }
        }

        /** Answers a refused request ourselves and ends the connection. */
        awaitable<void> refuse(const HeadError &Error)
        {
            switch (Error.Fault)
            {
            case HeadFault::Malformed:
                ++R.Counters.RejectedMalformed;
                break;
            case HeadFault::Framing:
                ++R.Counters.RejectedFraming;
                break;
            case HeadFault::TooLarge:
                ++R.Counters.RejectedTooLarge;
                break;
            case HeadFault::Method:
                ++R.Counters.RejectedMethod;
                break;
            }
            co_await sendError(Error.Status, Error.Message);
        }

        awaitable<void> sendError(int Status, std::string_view Message, bool RetryAfter = false)
        {
            const std::string Bytes = buildErrorResponse(Status, Message, RetryAfter);
            ResponseDeadline = Clock::now() + R.Opt.WriteTimeout;
            if (co_await writeClient(Bytes.data(), Bytes.size()))
                co_await lingerClose();
        }

        /** FIN to the client, then reads and discards until it closes, at most `ClosingLinger`. */
        awaitable<void> lingerClose()
        {
            boost::system::error_code Ec;
            Client.shutdown(tcp::socket::shutdown_send, Ec);
            In.clear();
            const Clock::time_point End = Clock::now() + R.Opt.ClosingLinger;
            for (;;)
            {
                const auto Left = remaining(End);
                if (Left <= Clock::duration::zero())
                {
                    ++R.Counters.ClosedLingering;
                    co_return;
                }
                co_await Client.async_read_some(asio::buffer(Buffer.data(), Buffer.size()),
                                                asio::cancel_after(Left, asio::redirect_error(asio::use_awaitable, Ec)));
                if (Ec)
                {
                    if (Ec == asio::error::operation_aborted && !Forced)
                        ++R.Counters.ClosedLingering;
                    co_return;
                }
            }
        }

        // ---- writing -----------------------------------------------------------------------------------------------------

        /**
         * Writes to the client within `ResponseDeadline` (the whole answer) and, if `WriteStallTimeout` is on, without a pause
         * of that length in which no write of up to `WRITE_CHUNK` (16 KiB) completes; false (and counted: `ClosedWriteTimeout` or `ClosedWriteStall`) if
         * that failed. The data is handed to the socket in chunks, so that every chunk the client takes is progress.
         */
        awaitable<bool> writeClient(const char *Data, std::size_t Size)
        {
            while (Size > 0)
            {
                const auto Left = remaining(ResponseDeadline);
                if (Left <= Clock::duration::zero())
                {
                    ++R.Counters.ClosedWriteTimeout;
                    co_return false;
                }
                const bool StallLimits = R.Opt.WriteStallTimeout > std::chrono::milliseconds::zero() && R.Opt.WriteStallTimeout < Left;
                const Clock::duration Limit = StallLimits ? Clock::duration(R.Opt.WriteStallTimeout) : Left;
                boost::system::error_code Ec;
                const std::size_t N = co_await Client.async_write_some(asio::buffer(Data, std::min(Size, WRITE_CHUNK)),
                                                                       asio::cancel_after(Limit, asio::redirect_error(asio::use_awaitable, Ec)));
                if (Ec)
                {
                    if (Ec == asio::error::operation_aborted && !Forced)
                        ++(StallLimits ? R.Counters.ClosedWriteStall : R.Counters.ClosedWriteTimeout);
                    co_return false;
                }
                Data += N;
                Size -= N;
            }
            co_return true;
        }

        // ---- the backend -------------------------------------------------------------------------------------------------

        enum class Borrow
        {
            Ok,
            /** The overall deadline passed while waiting for a free connection or connecting. */
            TimedOut,
            /** No connection to the HTTP server could be made. */
            Unreachable,
            /** `MaxWaitingRequests` requests already wait for a connection. */
            Overloaded,
            /** The relay is stopping. */
            Gone
        };

        enum class HeadWait
        {
            Ok,
            TimedOut,
            Failed
        };

        /** Connects `Conn` (already in place, so that a stop can close it). */
        awaitable<Borrow> connectBackend(Clock::time_point Deadline)
        {
            boost::system::error_code Ec;
            const auto Left = remaining(Deadline);
            if (Left <= Clock::duration::zero())
                co_return Borrow::TimedOut;
            co_await Conn->Socket.async_connect(tcp::endpoint(asio::ip::address_v4::loopback(), R.BackendPort),
                                                asio::cancel_after(std::min<Clock::duration>(R.Opt.BackendConnectTimeout, Left),
                                                                   asio::redirect_error(asio::use_awaitable, Ec)));
            if (Forced)
                co_return Borrow::Gone;
            if (Ec)
                co_return Ec == asio::error::operation_aborted && remaining(Deadline) <= Clock::duration::zero() ? Borrow::TimedOut
                                                                                                                 : Borrow::Unreachable;
            Conn->Socket.set_option(tcp::no_delay(true), Ec);
            Conn->Socket.set_option(asio::socket_base::linger(true, 0), Ec); // an RST, never a TIME_WAIT on our port
            Conn->Socket.non_blocking(true, Ec);                             // for the peek of quiet(); asynchronous I/O is unaffected
            ++R.Counters.BackendConnectionsOpened;
            co_return Borrow::Ok;
        }

        /**
         * Takes a connection to the HTTP server into `Conn` (state Limited, counted in the pool): an idle one that is still
         * quiet, else a new one while the pool has room, else waits for a connection or a slot that a waker hands to it (first
         * come, first served). All of it within `Deadline` (part of `BackendResponseTimeout`); a request whose time has run
         * out takes nothing.
         */
        awaitable<Borrow> borrowBackend(Clock::time_point Deadline, bool HaveSlot = false)
        {
            // `HaveSlot`: a slot of the pool that this request owns and has not yet put a connection into (a retry keeps the slot
            // of the connection that died: it does not queue again)
            for (;;)
            {
                if (Forced || remaining(Deadline) <= Clock::duration::zero())
                {
                    if (HaveSlot)
                        R.slotFreed();
                    co_return Forced ? Borrow::Gone : Borrow::TimedOut;
                }
                if (!HaveSlot && R.Waiters.empty()) // (somebody waits: they are served first, even if something looks free)
                {
                    while (!R.IdleConns.empty())
                    {
                        std::unique_ptr<BackendConn> Candidate = std::move(R.IdleConns.back());
                        R.IdleConns.pop_back();
                        if (quiet(Candidate->Socket))
                        {
                            Candidate->Where = BackendConn::State::Limited;
                            ++R.PoolBusy;
                            Conn = std::move(Candidate);
                            R.publishGauges();
                            co_return Borrow::Ok;
                        }
                        R.discardBackend(std::move(Candidate)); // the HTTP server closed it (or sent something it should not have)
                    }
                    R.publishGauges();
                    if (R.PoolBusy < R.PoolLimit)
                    {
                        // (the allocation comes first: if it throws, no slot is taken)
                        Conn = std::make_unique<BackendConn>(R.Io);
                        ++R.PoolBusy;
                        R.publishGauges();
                        HaveSlot = true;
                    }
                }
                if (HaveSlot)
                {
                    if (!Conn)
                    {
                        try
                        {
                            Conn = std::make_unique<BackendConn>(R.Io);
                        }
                        catch (...)
                        {
                            R.slotFreed();
                            throw;
                        }
                    }
                    R.noteOpened();
                    const Borrow Result = co_await connectBackend(Deadline);
                    if (Result != Borrow::Ok)
                        R.discardBackend(std::move(Conn), false); // (frees the slot: the next waiter gets it)
                    co_return Result;
                }
                if (R.Waiters.size() >= R.MaxWaiting)
                    co_return Borrow::Overloaded;
                Impl::Waiter W(R.Io, Deadline);
                W.Timer.expires_at(Deadline);
                R.Waiters.push_back(&W);
                ++R.Counters.BackendWaited;
                WaitTimer = &W.Timer;
                R.publishGauges();
                boost::system::error_code Ec;
                try
                {
                    co_await W.Timer.async_wait(asio::redirect_error(asio::use_awaitable, Ec));
                }
                catch (...)
                {
                    // The wait could not even start (an allocation failed while the operation was initiated; with `use_awaitable`
                    // the initiation runs after the coroutine has suspended, and the exception is delivered when it resumes):
                    // `W` is destroyed while this unwinds, but `Waiters` (owned by the relay) and `WaitTimer` still point at it.
                    // Nobody can have notified `W` in between (everything runs on the one I/O thread and no waker ran between
                    // the push into `Waiters` and this resumption: the failed initiation never armed the timer), so only these two
                    // have to be undone.
                    // This is deliberately no destructor guard of `W`: a coroutine frame may be destroyed at the teardown of the
                    // io_context, when `Waiters` no longer exists; this catch only runs when the exception is really thrown here.
                    WaitTimer = nullptr;
                    R.Waiters.remove(&W);
                    R.publishGauges();
                    throw;
                }
                WaitTimer = nullptr;
                if (!W.Notified)
                {
                    R.Waiters.remove(&W);
                    R.publishGauges();
                }
                if (W.Handed)
                {
                    std::unique_ptr<BackendConn> Given = std::move(W.Handed);
                    if (Forced || remaining(Deadline) <= Clock::duration::zero())
                    {
                        // (the deadline ran out between the hand-over and now: the next waiter gets it)
                        if (Forced)
                            R.discardBackend(std::move(Given));
                        else
                            R.connectionFreed(std::move(Given));
                        co_return Forced ? Borrow::Gone : Borrow::TimedOut;
                    }
                    if (quiet(Given->Socket))
                    {
                        Conn = std::move(Given);
                        co_return Borrow::Ok;
                    }
                    // the HTTP server closed it meanwhile: it is replaced by a new one in the same slot
                    R.closeKeepingSlot(Given);
                    HaveSlot = true;
                }
                else if (W.SlotGranted)
                    HaveSlot = true;
            }
        }

        /** Reads the head of the answer into `Response` (bytes behind it stay there); `HeadEnd` is its size. Within `Deadline`. */
        awaitable<HeadWait> readResponseHead(bool &SawBytes, Clock::time_point Deadline)
        {
            Response.clear();
            std::size_t ScanFrom = 0;
            for (;;)
            {
                const std::size_t End = findHeadEnd(Response, ScanFrom);
                if (End != std::string::npos)
                {
                    HeadEnd = End;
                    co_return HeadWait::Ok;
                }
                if (Response.size() > RESPONSE_HEAD_LIMIT)
                    co_return HeadWait::Failed;
                const auto Left = remaining(Deadline);
                if (Left <= Clock::duration::zero())
                    co_return HeadWait::TimedOut;
                boost::system::error_code Ec;
                const std::size_t N = co_await Conn->Socket.async_read_some(
                    asio::buffer(Buffer.data(), Buffer.size()), asio::cancel_after(Left, asio::redirect_error(asio::use_awaitable, Ec)));
                if (Ec)
                    co_return Ec == asio::error::operation_aborted && !Forced ? HeadWait::TimedOut : HeadWait::Failed;
                SawBytes = true;
                ScanFrom = resumeAt(Response.size());
                Response.append(Buffer.data(), N);
                noteBuffered(Buffer.size());
            }
        }

        /** Writes the request to `Conn` and reads the head of the answer, all within `Deadline`. */
        awaitable<HeadWait> exchange(const std::string &BackendHead, bool &SawBytes, Clock::time_point Deadline)
        {
            const auto Left = remaining(Deadline);
            if (Left <= Clock::duration::zero())
                co_return HeadWait::TimedOut;
            boost::system::error_code Ec;
            co_await asio::async_write(Conn->Socket, asio::buffer(BackendHead),
                                       asio::cancel_after(std::min<Clock::duration>(R.Opt.WriteTimeout, Left),
                                                          asio::redirect_error(asio::use_awaitable, Ec)));
            if (Ec)
                co_return Ec == asio::error::operation_aborted && !Forced ? HeadWait::TimedOut : HeadWait::Failed;
            co_return co_await readResponseHead(SawBytes, Deadline);
        }

        /**
         * The answer head of the HTTP server carries `X-DT-Static` (only the router sets it, and this is the only place that
         * reads it: on an answer of OUR backend connection): the answer is an embedded docs file. The backend connection is
         * released first, exactly like after a small answer; then the head (the backend's head without the private header and
         * with the length of the file) and the body (HEAD: none) are written to the client straight from the read-only embedded
         * bytes: no copy, no body copy slot, no backend connection while the client reads (or does not). The write is bounded by
         * `WriteTimeout` and `WriteStallTimeout` like every answer. A marker that is not believable (unknown file, twice, an
         * answer that is not an empty 200) is a 502: it must not happen.
         */
        awaitable<Next> serveStatic(const RequestHead &Head, const ResponseInfo &Info, bool Surplus, bool Framed, Next After)
        {
            std::optional<std::string_view> Asset;
            if (Info.StaticAsset && !Info.StaticInvalid && Info.Status == 200 && Info.ContentLength && *Info.ContentLength == 0 &&
                !Info.Unexpected)
                Asset = findEmbeddedApiDoc(*Info.StaticAsset);
            if (!Asset)
            {
                DT_LOG_ERROR() << "REST API relay: the HTTP server marked an answer as a static asset that the relay cannot serve "
                                  "(unknown file or malformed answer; this must not happen)";
                ++R.Counters.BackendFailures;
                ++R.Counters.BadGateways;
                R.discardBackend(std::move(Conn));
                co_await sendError(502, "the HTTP server of the REST API sent an invalid answer");
                co_return Next::Drop;
            }
            std::string ClientHead = buildStaticAnswerHead(std::string_view(Response).substr(0, HeadEnd), Asset->size());
            const bool Clean = Framed && !Surplus && quiet(Conn->Socket);
            if (R.Opt.BeforeReleaseHookForTests)
                R.Opt.BeforeReleaseHookForTests(Head.Target);
            if (Clean)
                R.connectionFreed(std::move(Conn));
            else
                R.discardBackend(std::move(Conn));
            std::string().swap(Response);
            const bool WithBody = !responseHasNoBody(Head.Method, Info.Status);
            ResponseDeadline = Clock::now() + R.Opt.WriteTimeout;
            bool Delivered = co_await writeClient(ClientHead.data(), ClientHead.size());
            std::string().swap(ClientHead);
            if (Delivered && WithBody)
                Delivered = co_await writeClient(Asset->data(), Asset->size());
            if (!Delivered)
                co_return Next::Drop;
            ++R.Counters.Forwarded;
            ++R.Counters.StaticServed;
            if (WithBody)
                R.Counters.StaticBytes += Asset->size();
            co_return Surplus ? Next::CloseGraceful : After;
        }

        /** Forwards one request and relays the answer. Whatever `Conn` still holds afterwards is discarded (abortive close). */
        awaitable<Next> forward(const RequestHead &Head)
        {
            const Next Result = co_await forwardRequest(Head);
            R.discardBackend(std::move(Conn));
            co_return Result;
        }

        awaitable<Next> forwardRequest(const RequestHead &Head)
        {
            const std::string BackendHead = buildBackendHead(Head, R.Opt.Secret, Peer);
            // ONE deadline for everything up to the head of the answer: the wait for a free connection, the connect, the
            // request, and the answer of the HTTP server (which waits for a worker, the login check and the database)
            const Clock::time_point Deadline =
                Clock::now() + (R.Opt.ResponseTimeoutForTests ? R.Opt.ResponseTimeoutForTests(Head.Target) : R.Opt.BackendResponseTimeout);
            bool KeepSlot = false; // a retry continues in the slot of the connection that died
            for (int Attempt = 0;; ++Attempt)
            {
                const bool HadSlot = std::exchange(KeepSlot, false);
                switch (co_await borrowBackend(Deadline, HadSlot))
                {
                case Borrow::Gone:
                    co_return Next::Drop;
                case Borrow::TimedOut:
                    ++R.Counters.BackendTimeouts;
                    co_await sendError(504, "the HTTP server of the REST API did not answer in time");
                    co_return Next::Drop;
                case Borrow::Unreachable:
                    ++R.Counters.RejectedBackend;
                    co_await sendError(503, "the HTTP server of the REST API is not available");
                    co_return Next::Drop;
                case Borrow::Overloaded:
                    ++R.Counters.RejectedWaitQueue;
                    co_await sendError(503, "the REST API is overloaded");
                    co_return Next::Drop;
                case Borrow::Ok:
                    break;
                }
                const bool Reused = Conn->Used;
                bool SawBytes = false;
                const HeadWait Waited = co_await exchange(BackendHead, SawBytes, Deadline);
                if (Waited == HeadWait::Ok)
                    break;
                // a kept connection that the HTTP server closed in the meantime: once more. Every forwarded request is repeated
                // like this (whatever its method: the API has no state-changing route, the router answers 405/404 to the rest),
                // and the request never reached a worker: the connection was dead before the first byte of an answer. The retry
                // stays in its slot (the dead connection is closed WITHOUT giving the slot to the first waiter): a request that
                // has waited already must not queue again behind those that came later.
                if (!Forced && Waited != HeadWait::TimedOut && Reused && !SawBytes && Attempt == 0)
                {
                    R.closeKeepingSlot(Conn);
                    KeepSlot = true;
                    continue;
                }
                R.discardBackend(std::move(Conn));
                if (Forced)
                    co_return Next::Drop;
                if (Waited == HeadWait::TimedOut)
                {
                    ++R.Counters.BackendTimeouts;
                    co_await sendError(504, "the HTTP server of the REST API did not answer in time");
                    co_return Next::Drop;
                }
                ++R.Counters.BackendFailures;
                ++R.Counters.BadGateways;
                co_await sendError(502, "the HTTP server of the REST API closed the connection without a valid answer");
                co_return Next::Drop;
            }

            const ResponseInfo Info = parseResponseHead(std::string_view(Response).substr(0, HeadEnd));
            if (!Info.Valid || (Info.Status >= 100 && Info.Status < 200))
            {
                ++R.Counters.BackendFailures;
                ++R.Counters.BadGateways;
                R.discardBackend(std::move(Conn));
                co_await sendError(502, "the HTTP server of the REST API sent an invalid answer");
                co_return Next::Drop;
            }
            const bool NoBody = responseHasNoBody(Head.Method, Info.Status);
            const bool UntilClose = !NoBody && (Info.Unexpected || !Info.ContentLength);
            const std::size_t BodyLength = NoBody || UntilClose ? 0 : *Info.ContentLength;
            std::size_t Extra = Response.size() - HeadEnd;
            bool Surplus = false;
            if (!UntilClose && Extra > BodyLength)
            {
                Extra = BodyLength; // more than the answer: not ours to forward
                Surplus = true;
            }
            // The connection is clean (may go back to the pool) when the answer is cleanly framed and nothing is pending on it
            // (no surplus byte, no FIN). Bytes that arrive later cannot be seen here; they would break the next answer, whose
            // status line and framing are checked as strictly. Whatever is left in `Conn` is discarded by forward().
            const bool Framed = !(Info.Close || Info.Unexpected || UntilClose);
            const Next After = Head.Close || Info.Close || Info.Unexpected || UntilClose ? Next::CloseGraceful : Next::KeepOpen;

            // A static asset (an embedded docs file): the HTTP server says WHICH file; the relay writes it (see serveStatic()).
            if (Info.StaticAsset || Info.StaticInvalid)
                co_return co_await serveStatic(Head, Info, Surplus, Framed, After);

            if (!UntilClose && BodyLength <= SMALL_ANSWER_LIMIT)
            {
                // A small answer is read COMPLETELY (the head and the body) before the client gets a byte, so that the backend
                // connection is back in the pool whatever the client does next: a client that does not read cannot pin it.
                const std::size_t Total = HeadEnd + BodyLength;
                while (Response.size() < Total)
                {
                    const auto Time = remaining(Deadline);
                    if (Time <= Clock::duration::zero())
                    {
                        ++R.Counters.BackendTimeouts;
                        R.discardBackend(std::move(Conn));
                        co_await sendError(504, "the HTTP server of the REST API did not answer in time");
                        co_return Next::Drop;
                    }
                    boost::system::error_code Ec;
                    const std::size_t N = co_await Conn->Socket.async_read_some(
                        asio::buffer(Buffer.data(), std::min(Buffer.size(), Total - Response.size())),
                        asio::cancel_after(Time, asio::redirect_error(asio::use_awaitable, Ec)));
                    if (Ec)
                    {
                        const bool TimedOut = Ec == asio::error::operation_aborted && !Forced;
                        R.discardBackend(std::move(Conn));
                        if (Forced)
                            co_return Next::Drop;
                        if (TimedOut)
                        {
                            ++R.Counters.BackendTimeouts;
                            co_await sendError(504, "the HTTP server of the REST API did not answer in time");
                        }
                        else
                        {
                            ++R.Counters.BackendFailures;
                            ++R.Counters.BadGateways;
                            co_await sendError(502, "the HTTP server of the REST API closed the connection without a valid answer");
                        }
                        co_return Next::Drop;
                    }
                    Response.append(Buffer.data(), N);
                    noteBuffered(Buffer.size());
                }
                Response.resize(Total); // (a surplus is not ours to forward)
                const bool Clean = Framed && !Surplus && quiet(Conn->Socket);
                if (R.Opt.BeforeReleaseHookForTests)
                    R.Opt.BeforeReleaseHookForTests(Head.Target);
                if (Clean)
                    R.connectionFreed(std::move(Conn));
                else
                    R.discardBackend(std::move(Conn));
                ResponseDeadline = Clock::now() + R.Opt.WriteTimeout;
                const bool Delivered = co_await writeClient(Response.data(), Response.size());
                std::string().swap(Response);
                if (!Delivered)
                    co_return Next::Drop;
                ++R.Counters.Forwarded;
                co_return Surplus ? Next::CloseGraceful : After;
            }

            // A long answer is streamed. Its head is here, so the connection leaves the limited set of the pool NOW: a client
            // that reads slowly (or not at all) holds only this connection of its own, not a place of the pool. Only while the
            // caps of body copies allow it (each copy keeps the whole unsent answer alive in the HTTP server). Else the answer
            // is NOT streamed and no slot is kept: the connection is discarded (abortively: the HTTP server drops its rendered
            // answer), its slot goes on to the first waiter, and the client gets `503` + `Retry-After` and is closed. So a long
            // answer never streams while it holds a pool slot, and a client that does not read cannot pin the pool.
            if (!R.leaveLimited(*Conn, IpKey))
            {
                R.discardBackend(std::move(Conn));
                std::string().swap(Response);
                co_await sendError(503, "the REST API is busy with large answers, try again", true);
                co_return Next::Drop;
            }
            ResponseDeadline = Clock::now() + R.Opt.WriteTimeout;
            if (!co_await writeClient(Response.data(), HeadEnd + Extra))
                co_return Next::Drop;
            std::size_t Left = UntilClose ? 0 : BodyLength - Extra;
            std::string().swap(Response);
            bool Complete = true;
            while (UntilClose || Left > 0)
            {
                const std::size_t Want = UntilClose ? Buffer.size() : std::min(Buffer.size(), Left);
                const auto Time = remaining(ResponseDeadline);
                if (Time <= Clock::duration::zero())
                {
                    ++R.Counters.ClosedWriteTimeout;
                    co_return Next::Drop;
                }
                boost::system::error_code Ec;
                const std::size_t N = co_await Conn->Socket.async_read_some(
                    asio::buffer(Buffer.data(), Want), asio::cancel_after(Time, asio::redirect_error(asio::use_awaitable, Ec)));
                if (Ec)
                {
                    Complete = UntilClose && Ec == asio::error::eof; // the end of an answer without a length
                    break;
                }
                noteBuffered(Buffer.size()); // (the I/O chunk is what is held, like on the other paths)
                if (!co_await writeClient(Buffer.data(), N))
                    co_return Next::Drop;
                if (!UntilClose)
                    Left -= N;
            }
            if (!Complete)
            {
                ++R.Counters.BackendFailures;
                co_return Next::Drop; // (the client has the start of an answer: nothing to tell it any more)
            }
            ++R.Counters.Forwarded;
            // back to the pool if it has room for it, else closed (abortively)
            if (Framed && !Surplus && quiet(Conn->Socket))
                R.bodyFinished(std::move(Conn));
            co_return Surplus ? Next::CloseGraceful : After;
        }

        Impl &R;
        tcp::socket Client;
        /** The connection to the HTTP server that this request has borrowed (null between requests). */
        std::unique_ptr<BackendConn> Conn;
        /** The timer of a request that waits for a free backend connection (so that a stop can wake it). */
        asio::steady_timer *WaitTimer = nullptr;
        /** The size of the head of the answer in `Response`. */
        std::size_t HeadEnd = 0;
        const std::string Peer;
        const std::string IpKey;
        std::vector<char> Buffer;
        /** Bytes read from the client: at most one head and what one read brought behind it. */
        std::string In;
        /** The head of the answer being relayed and the body bytes that came with it. */
        std::string Response;
        Clock::time_point ResponseDeadline;
        bool InRequest = false;
        bool Forced = false;
    };

    // ---- the listener ---------------------------------------------------------------------------------------------------

    awaitable<void> Relay::Impl::acceptLoop()
    {
        for (;;)
        {
            boost::system::error_code Ec;
            tcp::socket Socket = co_await Acceptor->async_accept(asio::redirect_error(asio::use_awaitable, Ec));
            if (Ec)
            {
                if (Ec == asio::error::operation_aborted || !Acceptor->is_open())
                    co_return;
                // out of file handles (EMFILE, ENOBUFS), a connection that was reset before it was accepted: a short pause, no
                // busy loop, and the line in the log is rate-limited like every failed accept (a persistent error would
                // otherwise write ten lines a second)
                logAcceptFailure("accept failed", Ec.message().c_str());
                asio::steady_timer Pause(Io);
                Pause.expires_after(std::chrono::milliseconds(100));
                boost::system::error_code Ignored;
                co_await Pause.async_wait(asio::redirect_error(asio::use_awaitable, Ignored));
                continue;
            }
            if (Draining)
                continue;
            // One connection that cannot be set up (an allocation failed) must not end the listener for good: it is dropped
            // (the socket closes), logged (rate-limited) and the loop goes on, after a short pause (no busy loop on a machine
            // that is out of memory).
            bool Failed = false;
            try
            {
                accepted(std::move(Socket));
            }
            catch (const std::exception &Error)
            {
                Failed = true;
                logAcceptFailure("a connection could not be set up and was dropped", Error.what());
            }
            catch (...)
            {
                Failed = true;
                logAcceptFailure("a connection could not be set up and was dropped", "unknown exception");
            }
            if (Failed)
            {
                asio::steady_timer Pause(Io);
                boost::system::error_code Ignored;
                Pause.expires_after(std::chrono::milliseconds(50));
                co_await Pause.async_wait(asio::redirect_error(asio::use_awaitable, Ignored));
            }
        }
    }

    void Relay::Impl::logAcceptFailure(const char *What, const char *Detail) noexcept
    {
        try
        {
            const auto Now = Clock::now();
            if (LastAcceptErrorLog != Clock::time_point{} && Now - LastAcceptErrorLog < std::chrono::seconds(10))
            {
                ++AcceptErrorsSuppressed;
                return;
            }
            LastAcceptErrorLog = Now;
            DT_LOG_ERROR() << "REST API relay: " << What << ": " << Detail << " (" << AcceptErrorsSuppressed
                           << " more since the last message)";
            AcceptErrorsSuppressed = 0;
        }
        catch (...)
        {
        }
    }

    void Relay::Impl::accepted(tcp::socket Socket)
    {
        boost::system::error_code Ec;
        const tcp::endpoint Remote = Socket.remote_endpoint(Ec);
        if (Ec)
            return;
        ++Counters.Accepted;
        if (Counters.Open.load() >= Opt.MaxConnections)
        {
            ++Counters.RefusedConnectionLimit;
            return; // the socket closes
        }
        const std::string PeerText = addressText(Remote.address()); // what the HTTP server and the throttle are told
        std::string Key = clientAddressKey(Remote.address());       // what the per-address caps count (IPv6: the /64 prefix)
        if (!Opt.BehindProxy && Opt.MaxConnectionsPerIp != 0)
        {
            const auto It = PerIp.find(Key);
            if (It != PerIp.end() && It->second >= Opt.MaxConnectionsPerIp)
            {
                ++Counters.RefusedPerIpLimit;
                return;
            }
        }
        Socket.set_option(tcp::no_delay(true), Ec);
        if (Opt.ClientSendBufferForTests)
            Socket.set_option(asio::socket_base::send_buffer_size(static_cast<int>(*Opt.ClientSendBufferForTests)), Ec);
        // Exception-safe: everything that can throw (the session, the map entries, the spawn) comes BEFORE the counters change, or
        // is rolled back, so that a failure leaks neither `Open` nor a per-address count (the socket closes with the session).
        auto S = std::make_shared<Session>(*this, std::move(Socket), PeerText, Key);
        const auto Entry = PerIp.try_emplace(Key, 0).first;
        const auto Undo = [&] {
            if (Entry->second == 0)
                PerIp.erase(Entry); // (an entry with no connection must not stay)
        };
        try
        {
            Sessions.insert(S);
        }
        catch (...)
        {
            Undo();
            throw;
        }
        ++Entry->second;
        ++Counters.Open;
        try
        {
            asio::co_spawn(Io, Session::run(S), asio::detached);
        }
        catch (...)
        {
            --Counters.Open;
            --Entry->second;
            Sessions.erase(S);
            Undo();
            throw;
        }
    }

    void Relay::Impl::sessionEnded(const std::shared_ptr<Session> &S)
    {
        const auto It = PerIp.find(S->ipKey());
        if (It != PerIp.end() && --It->second == 0)
            PerIp.erase(It);
        Sessions.erase(S);
        --Counters.Open;
        notifyChanged();
    }

    void Relay::Impl::drain()
    {
        Draining = true;
        closeAcceptor();
        // forceClose() ends the connection task, which erases itself: work on a copy
        const std::vector<std::shared_ptr<Session>> Copy(Sessions.begin(), Sessions.end());
        for (const auto &S : Copy)
            S->closeIfIdle();
    }

    // ---- Relay ------------------------------------------------------------------------------------------------------------

    std::unique_ptr<Relay> Relay::bind(RelayOptions Options)
    {
        auto I = std::make_unique<Impl>(std::move(Options));
        I->PoolLimit = std::max<std::size_t>(1, std::min(I->Opt.BackendPoolSize, I->Opt.MaxConnections));
        I->MaxWaiting = I->Opt.MaxWaitingRequests;
        I->IdleConns.reserve(I->PoolLimit); // (so that putting a connection into the idle list can never throw)
        const tcp::endpoint &Endpoint = I->Opt.Listen;
        boost::system::error_code Ec;
        I->Acceptor = std::make_unique<tcp::acceptor>(I->Io);
        I->Acceptor->open(Endpoint.protocol(), Ec);
#ifndef _WIN32
        // (on Windows SO_REUSEADDR would let another process bind the same port)
        if (!Ec)
            I->Acceptor->set_option(asio::socket_base::reuse_address(true), Ec);
#endif
        if (!Ec)
            I->Acceptor->bind(Endpoint, Ec);
        if (!Ec)
            I->Acceptor->listen(asio::socket_base::max_listen_connections, Ec);
        if (!Ec)
            I->Local = I->Acceptor->local_endpoint(Ec);
        if (Ec)
            throw ApiStartError(ApiStartError::Kind::Bind, "cannot listen on " + Endpoint.address().to_string() + ":" +
                                                               std::to_string(Endpoint.port()) + ": " + Ec.message());
        return std::unique_ptr<Relay>(new Relay(std::move(I)));
    }

    Relay::Relay(std::unique_ptr<Impl> Implementation) : I(std::move(Implementation))
    {
    }

    Relay::~Relay()
    {
        stop();
    }

    tcp::endpoint Relay::localEndpoint() const
    {
        return I->Local;
    }

    void Relay::start(std::uint16_t BackendPort)
    {
        I->BackendPort = BackendPort;
        asio::co_spawn(I->Io, I->acceptLoop(), [](std::exception_ptr Failure) {
            if (!Failure)
                return;
            try
            {
                std::rethrow_exception(Failure);
            }
            catch (const std::exception &Error)
            {
                DT_LOG_ERROR() << "REST API relay: the accept loop failed: " << Error.what();
            }
            catch (...)
            {
                DT_LOG_ERROR() << "REST API relay: the accept loop failed";
            }
        });
        I->Work.emplace(asio::make_work_guard(I->Io));
        try
        {
            I->Thread = std::thread([P = I.get()] {
                // an exception that escapes a handler must not end the process: log it and go on with the next handler
                for (;;)
                {
                    try
                    {
                        P->Io.run();
                        return;
                    }
                    catch (const std::exception &Error)
                    {
                        DT_LOG_ERROR() << "REST API relay: an exception ended a handler: " << Error.what();
                    }
                    catch (...)
                    {
                        DT_LOG_ERROR() << "REST API relay: an exception ended a handler";
                    }
                    if (P->Io.stopped())
                        return;
                }
            });
        }
        catch (...)
        {
            I->Work.reset(); // the thread could not be created: nothing runs, the caller shuts the service down
            throw;
        }
    }

    void Relay::stopAccepting()
    {
        I->runOnIo([P = I.get()] { P->drain(); });
    }

    bool Relay::waitIdle(Clock::time_point Deadline)
    {
        std::unique_lock Lock(I->Mutex);
        return I->Changed.wait_until(Lock, Deadline, [this] { return I->Counters.Busy.load() == 0; });
    }

    void Relay::stop()
    {
        if (I->Stopped)
            return;
        I->Stopped = true;
        I->runOnIo([P = I.get()] {
            P->Draining = true;
            P->closeAcceptor();
            const std::vector<std::shared_ptr<Impl::Session>> Copy(P->Sessions.begin(), P->Sessions.end());
            for (const auto &S : Copy)
                S->forceClose();
            P->closeIdle();
        });
        if (I->Thread.joinable())
        {
            {
                // the connection tasks end with the closed sockets; whatever is left is destroyed with the io_context
                std::unique_lock Lock(I->Mutex);
                I->Changed.wait_for(Lock, CLOSE_LIMIT, [this] { return I->Counters.Open.load() == 0; });
            }
            I->Work.reset();
            I->Io.stop();
            I->Thread.join();
        }
        // the secret does not stay in memory longer than the relay (the copy in the options; the thread is gone)
        OPENSSL_cleanse(I->Opt.Secret.data(), I->Opt.Secret.size());
    }

    const RelayCounters &Relay::counters() const
    {
        return I->Counters;
    }
}
