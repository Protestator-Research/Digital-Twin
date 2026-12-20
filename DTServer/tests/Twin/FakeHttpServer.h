#pragma once

// A minimal fake HTTP server for the tests of the backend (Boost.Beast, one thread per connection). It answers every
// request with a fixed status and a small JSON body and records what it received. Every answer closes the connection.

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace DIGITAL_TWIN_SERVER::TestSupport
{
    struct RecordedRequest
    {
        std::string Method;
        std::string Target;
        /** Header names in lower case. */
        std::map<std::string, std::string> Headers;

        /** "METHOD target" plus the header lines, like the head of the request on the wire. */
        std::string head() const
        {
            std::string Text = Method + " " + Target + " HTTP/1.1\r\n";
            for (const auto &[Name, Value] : Headers)
                Text += Name + ": " + Value + "\r\n";
            return Text;
        }

        std::string header(const std::string &LowerName) const
        {
            const auto It = Headers.find(LowerName);
            return It == Headers.end() ? std::string() : It->second;
        }
    };

    class FakeHttpServer
    {
    public:
        /**
         * Listens on a free port of 127.0.0.1 and answers every request with `Status` (HTTP status code). With
         * `EchoAuthorization` the `error` field of the JSON body repeats the Authorization header of the request,
         * like a badly written server that reflects what it was sent.
         */
        explicit FakeHttpServer(unsigned Status, bool EchoAuthorization = false)
            : Shared(std::make_shared<SharedState>(Status, EchoAuthorization))
        {
            namespace asio = boost::asio;
            Shared->Acceptor.open(asio::ip::tcp::v4());
            Shared->Acceptor.bind({asio::ip::address_v4::loopback(), 0});
            Shared->Acceptor.listen();
            PortNumber = Shared->Acceptor.local_endpoint().port();
            AcceptThread = std::thread([State = Shared] { acceptLoop(State); });
        }

        FakeHttpServer(const FakeHttpServer &) = delete;
        FakeHttpServer &operator=(const FakeHttpServer &) = delete;

        ~FakeHttpServer()
        {
            boost::system::error_code Ignored;
            Shared->Acceptor.close(Ignored);
            if (AcceptThread.joinable())
                AcceptThread.join();
        }

        std::uint16_t port() const { return PortNumber; }

        std::vector<RecordedRequest> requests() const
        {
            std::lock_guard Lock(Shared->Mutex);
            return Shared->Requests;
        }

    private:
        struct SharedState
        {
            SharedState(unsigned Status, bool Echo) : Acceptor(Context), StatusCode(Status), EchoAuthorization(Echo) {}

            boost::asio::io_context Context;
            boost::asio::ip::tcp::acceptor Acceptor;
            unsigned StatusCode;
            bool EchoAuthorization;
            std::mutex Mutex;
            std::vector<RecordedRequest> Requests;
        };

        static void acceptLoop(const std::shared_ptr<SharedState> &State)
        {
            for (;;)
            {
                boost::asio::ip::tcp::socket Socket(State->Context);
                boost::system::error_code Error;
                State->Acceptor.accept(Socket, Error);
                if (Error)
                    return; // the acceptor was closed
                std::thread([State, Moved = std::move(Socket)]() mutable { serve(State, std::move(Moved)); }).detach();
            }
        }

        static void serve(const std::shared_ptr<SharedState> &State, boost::asio::ip::tcp::socket Socket)
        {
            namespace http = boost::beast::http;
            try
            {
                boost::beast::flat_buffer Buffer;
                http::request<http::string_body> Request;
                boost::system::error_code Error;
                http::read(Socket, Buffer, Request, Error);
                if (Error)
                    return;

                RecordedRequest Recorded;
                Recorded.Method = std::string(Request.method_string());
                Recorded.Target = std::string(Request.target());
                for (const auto &Field : Request)
                {
                    std::string Name(Field.name_string());
                    for (auto &Letter : Name)
                        Letter = static_cast<char>(std::tolower(static_cast<unsigned char>(Letter)));
                    Recorded.Headers[Name] = std::string(Field.value());
                }
                const std::string Authorization = Recorded.header("authorization");
                {
                    std::lock_guard Lock(State->Mutex);
                    State->Requests.push_back(std::move(Recorded));
                }

                http::response<http::string_body> Response(static_cast<http::status>(State->StatusCode), 11);
                Response.set(http::field::content_type, "application/json");
                Response.keep_alive(false);
                Response.body() = State->EchoAuthorization ? R"({"error":"rejected )" + Authorization + R"("})"
                                                           : std::string(R"({"error":"nope"})");
                Response.prepare_payload();
                http::write(Socket, Response, Error);
                Socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, Error);
            }
            catch (...)
            {
            }
        }

        std::shared_ptr<SharedState> Shared;
        std::uint16_t PortNumber = 0;
        std::thread AcceptThread;
    };

    /** A port on which nothing listens (it was free just now). */
    inline std::uint16_t closedPort()
    {
        boost::asio::io_context Context;
        boost::asio::ip::tcp::acceptor Acceptor(Context, {boost::asio::ip::address_v4::loopback(), 0});
        return Acceptor.local_endpoint().port();
    }
}
