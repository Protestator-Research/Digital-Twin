#pragma once

// A tiny HTTP server for the tests: answers every request with the same canned response (optionally after a delay or
// never) and records the requests. Blocking Asio sockets on 127.0.0.1 with an ephemeral port, one thread per connection.

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>

namespace DIGITAL_TWIN_SERVER::TestSupport
{
    struct FakeReply
    {
        /** The complete HTTP response. */
        std::string Raw;
        /** Waited after the request was read and before the answer is written. */
        std::chrono::milliseconds Delay{0};
        /** Accept the request and never answer (until the server is destroyed). */
        bool Hang = false;
    };

    inline FakeReply jsonReply(const std::string &Status, const std::string &Body)
    {
        FakeReply Reply;
        Reply.Raw = "HTTP/1.1 " + Status + "\r\nContent-Type: application/json\r\nContent-Length: " +
                    std::to_string(Body.size()) + "\r\nConnection: close\r\n\r\n" + Body;
        return Reply;
    }

    inline FakeReply hangingReply()
    {
        FakeReply Reply;
        Reply.Hang = true;
        return Reply;
    }

    class FakeLoginServer
    {
    public:
        explicit FakeLoginServer(FakeReply Reply)
            : Reply(std::move(Reply)),
              Acceptor(Io, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0))
        {
            Port = Acceptor.local_endpoint().port();
            AcceptThread = std::thread([this] { acceptLoop(); });
        }

        FakeLoginServer(const FakeLoginServer &) = delete;
        FakeLoginServer &operator=(const FakeLoginServer &) = delete;

        ~FakeLoginServer()
        {
            Stopped = true;
            boost::system::error_code Ec;
            // wake the blocking accept (the acceptor must still be open: connecting to a closed port takes seconds)
            try
            {
                boost::asio::io_context Other;
                boost::asio::ip::tcp::socket Wake(Other);
                Wake.connect({boost::asio::ip::make_address("127.0.0.1"), Port}, Ec);
            }
            catch (...)
            {
            }
            if (AcceptThread.joinable())
                AcceptThread.join();
            Acceptor.close(Ec);
            std::vector<std::thread> Threads;
            {
                std::lock_guard Lock(Mutex);
                Threads.swap(Handlers);
            }
            for (auto &T : Threads)
                T.join();
        }

        std::string url() const { return "http://127.0.0.1:" + std::to_string(Port) + "/login"; }
        std::uint16_t port() const { return Port; }

        std::size_t hits() const { return Hits.load(); }
        std::size_t maxConcurrent() const { return MaxActive.load(); }
        std::vector<std::string> requests() const
        {
            std::lock_guard Lock(Mutex);
            return Recorded;
        }

    private:
        void acceptLoop()
        {
            while (!Stopped)
            {
                auto Socket = std::make_shared<boost::asio::ip::tcp::socket>(Io);
                boost::system::error_code Ec;
                Acceptor.accept(*Socket, Ec);
                if (Ec || Stopped)
                    return;
                std::lock_guard Lock(Mutex);
                Handlers.emplace_back([this, Socket] { handle(*Socket); });
            }
        }

        bool sleepInterruptibly(std::chrono::milliseconds Total)
        {
            const auto End = std::chrono::steady_clock::now() + Total;
            while (std::chrono::steady_clock::now() < End)
            {
                if (Stopped)
                    return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return !Stopped;
        }

        void handle(boost::asio::ip::tcp::socket &Socket)
        {
            std::string Data;
            char Chunk[4096];
            boost::system::error_code Ec;
            for (;;)
            {
                const std::size_t N = Socket.read_some(boost::asio::buffer(Chunk), Ec);
                if (Ec || N == 0)
                    return;
                Data.append(Chunk, N);
                const std::size_t End = Data.find("\r\n\r\n");
                if (End == std::string::npos)
                    continue;
                std::string Head = Data.substr(0, End);
                for (char &C : Head)
                    C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
                std::size_t Length = 0;
                const std::size_t At = Head.find("content-length:");
                if (At != std::string::npos)
                    Length = static_cast<std::size_t>(std::atoll(Head.c_str() + At + 15));
                if (Data.size() >= End + 4 + Length)
                    break;
            }
            {
                std::lock_guard Lock(Mutex);
                Recorded.push_back(Data);
            }
            Hits.fetch_add(1);
            const std::size_t Now = Active.fetch_add(1) + 1;
            std::size_t Seen = MaxActive.load();
            while (Now > Seen && !MaxActive.compare_exchange_weak(Seen, Now))
            {
            }
            bool Answer = !Reply.Hang;
            if (Reply.Hang)
                sleepInterruptibly(std::chrono::hours(1));
            else if (Reply.Delay.count() > 0)
                Answer = sleepInterruptibly(Reply.Delay);
            // counted down BEFORE the answer: once a client has the answer, its slot is no longer counted here
            Active.fetch_sub(1);
            if (Answer)
            {
                boost::asio::write(Socket, boost::asio::buffer(Reply.Raw), Ec);
                Socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, Ec);
            }
        }

        FakeReply Reply;
        boost::asio::io_context Io;
        boost::asio::ip::tcp::acceptor Acceptor;
        std::uint16_t Port = 0;
        std::atomic<bool> Stopped{false};
        std::atomic<std::size_t> Hits{0};
        std::atomic<std::size_t> Active{0};
        std::atomic<std::size_t> MaxActive{0};
        mutable std::mutex Mutex;
        std::vector<std::string> Recorded;
        std::vector<std::thread> Handlers;
        std::thread AcceptThread;
    };
}
