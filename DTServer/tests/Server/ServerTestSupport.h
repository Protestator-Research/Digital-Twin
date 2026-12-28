#pragma once

// Helpers of the server tests: configuration files in a temporary directory, the headers of the other test directories
// (included, not copied), waiting for log lines.

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Api/ApiTestSupport.h"
#include "Auth/FakeLoginServer.h"
#include "Broker/PahoSupport.h"
#include "Broker/TlsTestSupport.h"
#include "Twin/TwinTestSupport.h"
#include "Logging/Log.h"
#include "Server/ServerApp.h"

namespace DIGITAL_TWIN_SERVER::ServerTest
{
    namespace TT = ::TwinTest;
    using Json = nlohmann::json;

    inline std::string environment(const char *Name)
    {
#ifdef _WIN32
        char *Value = nullptr;
        std::size_t Length = 0;
        if (_dupenv_s(&Value, &Length, Name) != 0 || Value == nullptr)
            return {};
        std::string Result(Value);
        std::free(Value);
        return Result;
#else
        const char *Value = std::getenv(Name);
        return Value == nullptr ? std::string() : std::string(Value);
#endif
    }

    /** An environment without any DT_* variable: the tests do not depend on the one of the machine. */
    inline EnvLookup noEnvironment()
    {
        return [](const std::string &) -> std::optional<std::string> { return std::nullopt; };
    }

    /** The configuration of a test server: plain MQTT on a free port, both protocol versions, no authentication. */
    inline Json baseConfig()
    {
        return Json{{"run", {{"mqtt", {{"port", 0}, {"authentication", "none"}, {"protocol_version", "both"}}}}}};
    }

    /** A configuration file in the directory; the arguments that make the server read it. */
    inline std::vector<std::string> argsFor(const Testing::TempDir &Dir, const Json &Config,
                                            const std::string &FileName = "config.json")
    {
        const auto File = Dir.write(FileName, Config.dump());
        return {"dt-server", "instance.config", File.string()};
    }

    /** Starts the server as it is; the errors reach the caller unchanged (for the tests of the errors: see `startError`). */
    inline std::unique_ptr<ServerApp> startAppUnguarded(const Testing::TempDir &Dir, const Json &Config,
                                                        std::shared_ptr<TwinBackend> Backend = std::make_shared<TT::FakeTwinBackend>())
    {
        return ServerApp::startFromArgs(argsFor(Dir, Config), std::move(Backend), noEnvironment());
    }

    /** Starts the server; a second start of the REST API in one process fails the test with a message that says what to do. */
    inline std::unique_ptr<ServerApp> startApp(const Testing::TempDir &Dir, const Json &Config,
                                               std::shared_ptr<TwinBackend> Backend = std::make_shared<TT::FakeTwinBackend>())
    {
        try
        {
            return ServerApp::startFromArgs(argsFor(Dir, Config), std::move(Backend), noEnvironment());
        }
        catch (const ServerStartError &Error)
        {
            // (the server wraps the error of the REST API into its own; not FAIL(): this helper returns a value)
            if (std::string(Error.what()).find("only once per process") == std::string::npos)
                throw;
            const std::string Message = "the REST API (Drogon) can be started only once per process: run this test in its own process (ctest does that; or --gtest_filter=Suite.Test)";
            ADD_FAILURE() << Message;
            throw std::runtime_error(Message);
        }
    }

    /** The message of the ServerStartError that starting with this configuration throws; fails the test if it starts. */
    inline std::string startError(const Testing::TempDir &Dir, const Json &Config,
                                  std::shared_ptr<TwinBackend> Backend = std::make_shared<TT::FakeTwinBackend>())
    {
        try
        {
            auto App = startAppUnguarded(Dir, Config, std::move(Backend));
            ADD_FAILURE() << "the server started, but should not";
            App->shutdown();
        }
        catch (const ServerStartError &Error)
        {
            return Error.what();
        }
        return {};
    }

    inline bool contains(const std::string &Text, const std::string &Part)
    {
        return Text.find(Part) != std::string::npos;
    }

    /** Waits (at most 30 s) until a log line contains `Part`. */
    inline bool logEventually(const ScopedLogCapture &Capture, const std::string &Part)
    {
        return Testing::eventually([&] { return Capture.contains(Part); }, std::chrono::seconds(30));
    }

    inline Testing::PahoClient::Settings plainSettings(bool V5 = false)
    {
        Testing::PahoClient::Settings Settings;
        Settings.V5 = V5;
        return Settings;
    }

    inline Testing::PahoClient::Settings withCredentials(const std::string &User, const std::string &Password, bool V5 = false)
    {
        Testing::PahoClient::Settings Settings = plainSettings(V5);
        Settings.Customize = [User, Password](mqtt::connect_options_builder &Builder) {
            Builder.user_name(User).password(Password);
        };
        return Settings;
    }

    /** A port nobody listens on (found by binding port 0 and closing the socket again). */
    inline std::uint16_t freePort()
    {
        boost::asio::io_context Io;
        boost::asio::ip::tcp::acceptor Acceptor(Io, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
        return Acceptor.local_endpoint().port();
    }
}
