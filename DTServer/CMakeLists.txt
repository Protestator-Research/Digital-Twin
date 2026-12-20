# The C++ server (port of DTServerRust): ONE CMake project with three targets.
#
#   DigitalTwinServerCore   static library with all sources of the server (everything below src/ except main.cpp)
#   DigitalTwinServer       the executable (src/main.cpp), links the library
#   DigitalTwinServerTests  ONE GTest executable with all tests of all modules (only when RUN_TESTS is on)
#
# The sources are listed per module below (Logging ... Server); Visual Studio shows the directories as filters.
#
# Add a source file : put it into the list of its module (header AND .cpp) and re-run CMake.
# Add a new module  : (1) make src/<Module>/ and tests/<Module>/; (2) add `set(DT_SRC_<MODULE> ...)` with a
#                     `list(TRANSFORM ... PREPEND ${DT_SERVER_DIR}/src/<Module>/)` below, in the position of its layer, and the list
#                     to `add_library(DigitalTwinServerCore ...)` AND to the `source_group(TREE ...)` call after it (that is what
#                     makes Visual Studio show the directory as a filter); (3) in the "Tests" section the same with
#                     `DT_TEST_<MODULE>`: the list, `add_executable(DigitalTwinServerTests ...)` and its `source_group`.
# Add a test file   : put it into the list of its module in the "Tests" section and re-run CMake. Tests need no entry for
#                     ctest: they are discovered from the executable (see the end of the file).
#
# Include style: `src/` and `tests/` are the include roots, so headers are included as "Broker/Limits.h" (server) and
# "Broker/BrokerTestSupport.h" (test support).
# 3.18 is needed for gtest_discover_tests(... DISCOVERY_MODE PRE_TEST). The root file keeps its own minimum.
cmake_minimum_required(VERSION 3.18)

project(DTServer CXX)

set(DT_SERVER_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(DT_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

# ---------------------------------------------------------------------------------------------------------------------
# Sources of the library, one block per module (order: lowest layer first).
# ---------------------------------------------------------------------------------------------------------------------

# Logging: leveled logger, redaction of secrets, text helpers.
set(DT_SRC_LOGGING
        Log.h
        Log.cpp
        Redact.h
        Text.h)
list(TRANSFORM DT_SRC_LOGGING PREPEND ${DT_SERVER_DIR}/src/Logging/)

# Config: command line, JSON file, environment and validation of the server configuration.
set(DT_SRC_CONFIG
        ServerConfig.h
        ServerConfig.cpp)
list(TRANSFORM DT_SRC_CONFIG PREPEND ${DT_SERVER_DIR}/src/Config/)

# Payload: wire formats of the MQTT payloads (time_point, connectToTwin, registerFunction, values, classify()); pure functions.
set(DT_SRC_PAYLOAD
        Json.h
        PayloadError.h
        TimePoint.h
        TimePoint.cpp
        TwinPayloads.h
        TwinPayloads.cpp
        Values.h
        Values.cpp)
list(TRANSFORM DT_SRC_PAYLOAD PREPEND ${DT_SERVER_DIR}/src/Payload/)

# Auth: authenticators (SysML login over HTTP), login throttling.
set(DT_SRC_AUTH
        Authenticator.h
        ThrottleConfig.h
        LoginThrottle.h
        LoginThrottle.cpp
        SysmlAuthOptions.h
        SysmlAuthenticator.h
        SysmlAuthenticator.cpp)
list(TRANSFORM DT_SRC_AUTH PREPEND ${DT_SERVER_DIR}/src/Auth/)

# Hub: the in-process message hub (topics, channels, immutable shared payloads).
set(DT_SRC_HUB
        Message.h
        Hub.h
        Hub.cpp
        HubChannel.cpp)
list(TRANSFORM DT_SRC_HUB PREPEND ${DT_SERVER_DIR}/src/Hub/)

# Broker: MQTT broker (codec, topics, subscriptions, sessions, TLS, connections, listener, PostgreSQL session store).
# PgSessionEmbeddedSchema.cpp.in is only listed for the IDE: the generated PgSessionEmbeddedSchema.cpp is added below.
set(DT_SRC_BROKER
        Protocol.h
        Limits.h
        SessionStore.h
        SessionStore.cpp
        Codec.h
        Codec.cpp
        Topic.h
        Topic.cpp
        Subscriptions.h
        Subscriptions.cpp
        Tracker.h
        Tracker.cpp
        ThreadChecker.h
        ThreadChecker.cpp
        SessionOut.h
        SessionOut.cpp
        ClientSession.h
        ClientSession.cpp
        BrokerHub.h
        BrokerHub.cpp
        BrokerCore.h
        BrokerCore.cpp
        Tls.h
        Tls.cpp
        Connection.h
        Connection.cpp
        Broker.h
        Broker.cpp
        PgSessionEmbeddedSchema.h
        PgSessionEmbeddedSchema.cpp.in
        PgSessionLogic.h
        PgSessionLogic.cpp
        PgSessionWriter.h
        PgSessionWriter.cpp
        PgSessionStore.h
        PgSessionStore.cpp)
list(TRANSFORM DT_SRC_BROKER PREPEND ${DT_SERVER_DIR}/src/Broker/)

# Twin: connection to the digital twin (backend facade, store monitor, twin service on the hub).
set(DT_SRC_TWIN
        TwinBackend.h
        TwinBackend.cpp
        FacadeBackend.h
        FacadeBackend.cpp
        TwinThreads.h
        StoreMonitor.h
        StoreMonitor.cpp
        TwinService.h
        TwinService.cpp)
list(TRANSFORM DT_SRC_TWIN PREPEND ${DT_SERVER_DIR}/src/Twin/)

# Api: read-only REST API (our relay on Boost.Asio in front of Drogon, libpqxx, embedded OpenAPI/Swagger documents).
# EmbedDocs.cmake is a helper script (run at build time, see below), listed for the IDE only.
set(DT_SRC_API
        ApiError.h
        ApiTime.h
        ApiTime.cpp
        HttpTypes.h
        HttpTypes.cpp
        Model.h
        Model.cpp
        Sql.h
        BasicAuth.h
        BasicAuth.cpp
        Docs.h
        Docs.cpp
        Database.h
        Database.cpp
        Router.h
        Router.cpp
        ApiService.h
        ApiService.cpp
        RequestHead.h
        RequestHead.cpp
        Relay.h
        Relay.cpp
        HostLog.h
        HostLog.cpp
        EmbedDocs.cmake)
list(TRANSFORM DT_SRC_API PREPEND ${DT_SERVER_DIR}/src/Api/)

# Server: the start-up and shutdown sequence of the server (port of main.rs); main() is in src/main.cpp.
set(DT_SRC_SERVER
        ServerApp.h
        ServerApp.cpp)
list(TRANSFORM DT_SRC_SERVER PREPEND ${DT_SERVER_DIR}/src/Server/)

# ---------------------------------------------------------------------------------------------------------------------
# Generated sources (at build time, nothing is checked in)
# ---------------------------------------------------------------------------------------------------------------------

# The documents of the API (docs/api: OpenAPI, Swagger UI) are embedded as byte arrays. The source is generated at BUILD
# time (src/Api/EmbedDocs.cmake run with `cmake -P`; a script, not a project file, so it stays a separate helper), so
# configuring stays fast and an edit of a document rebuilds the library.
set(DT_API_DOCS_DIR ${DT_SERVER_DIR}/docs/api)
file(GLOB_RECURSE DT_API_DOC_FILES CONFIGURE_DEPENDS ${DT_API_DOCS_DIR}/*)
set(DT_API_EMBEDDED_DOCS_CPP ${DT_GENERATED_DIR}/Api/EmbeddedDocs.cpp)
add_custom_command(
        OUTPUT ${DT_API_EMBEDDED_DOCS_CPP}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${DT_GENERATED_DIR}/Api
        COMMAND ${CMAKE_COMMAND} "-DDOCS_DIR=${DT_API_DOCS_DIR}" "-DOUTPUT=${DT_API_EMBEDDED_DOCS_CPP}"
                -P ${DT_SERVER_DIR}/src/Api/EmbedDocs.cmake
        DEPENDS ${DT_API_DOC_FILES} ${DT_SERVER_DIR}/src/Api/EmbedDocs.cmake
        COMMENT "Embedding the API documents"
        VERBATIM)

# PostgreSQL session store: the schema is embedded at configure time (sql/0001_mqtt_session.sql is the only copy of its text).
file(READ ${DT_SERVER_DIR}/sql/0001_mqtt_session.sql DT_PG_SESSION_SCHEMA_SQL)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${DT_SERVER_DIR}/sql/0001_mqtt_session.sql)
set(DT_PG_SESSION_SCHEMA_CPP ${DT_GENERATED_DIR}/Broker/PgSessionEmbeddedSchema.cpp)
configure_file(${DT_SERVER_DIR}/src/Broker/PgSessionEmbeddedSchema.cpp.in ${DT_PG_SESSION_SCHEMA_CPP} @ONLY)

# <libpq-fe.h> (PQconninfoParse validates database URLs): the Conan package of libpq does not put its include directory on
# the PostgreSQL::PostgreSQL target, so it is looked for next to the package folder that Conan reports, then in the system
# (libpq-dev: /usr/include/postgresql).
find_path(DT_LIBPQ_INCLUDE_DIR libpq-fe.h
        HINTS ${libpq_PACKAGE_FOLDER_RELEASE} ${libpq_PACKAGE_FOLDER_DEBUG} ${libpq_PACKAGE_FOLDER_RELWITHDEBINFO}
              ${libpq_PACKAGE_FOLDER_MINSIZEREL} ${PostgreSQL_INCLUDE_DIRS}
        PATH_SUFFIXES include include/postgresql)
if(NOT DT_LIBPQ_INCLUDE_DIR)
    message(FATAL_ERROR "libpq-fe.h not found (needed by the REST API and the session store); install libpq's development files or set DT_LIBPQ_INCLUDE_DIR")
endif()

# Debug builds (or -DDT_BROKER_THREAD_CHECKS=ON) verify that broker state is only touched from one thread (ThreadChecker.h).
option(DT_BROKER_THREAD_CHECKS "Check that broker state is used from a single thread" OFF)

# Warnings and the like, applied to the library, the executable and the tests.
function(dt_server_compile_options target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX- /bigobj)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# ---------------------------------------------------------------------------------------------------------------------
# Target 1: DigitalTwinServerCore (everything but main())
# ---------------------------------------------------------------------------------------------------------------------
add_library(DigitalTwinServerCore STATIC
        ${DT_SRC_LOGGING}
        ${DT_SRC_CONFIG}
        ${DT_SRC_PAYLOAD}
        ${DT_SRC_AUTH}
        ${DT_SRC_HUB}
        ${DT_SRC_BROKER}
        ${DT_SRC_TWIN}
        ${DT_SRC_API}
        ${DT_SRC_SERVER}
        ${DT_API_EMBEDDED_DOCS_CPP}
        ${DT_PG_SESSION_SCHEMA_CPP})
# Generated files are not found by the directory structure of the IDE: they get their own filter.
source_group(TREE ${DT_SERVER_DIR} FILES
        ${DT_SRC_LOGGING} ${DT_SRC_CONFIG} ${DT_SRC_PAYLOAD} ${DT_SRC_AUTH} ${DT_SRC_HUB} ${DT_SRC_BROKER}
        ${DT_SRC_TWIN} ${DT_SRC_API} ${DT_SRC_SERVER})
source_group(generated FILES ${DT_API_EMBEDDED_DOCS_CPP} ${DT_PG_SESSION_SCHEMA_CPP})
# The .cpp.in template and the script are not compiled.
set_source_files_properties(${DT_SERVER_DIR}/src/Broker/PgSessionEmbeddedSchema.cpp.in
        ${DT_SERVER_DIR}/src/Api/EmbedDocs.cmake PROPERTIES HEADER_FILE_ONLY TRUE)

# PUBLIC: what the headers, the executable and the tests need. Include roots, C++20 and the definitions of Asio/Windows.
target_include_directories(DigitalTwinServerCore PUBLIC ${DT_SERVER_DIR}/src ${DT_LIBPQ_INCLUDE_DIR})
target_compile_features(DigitalTwinServerCore PUBLIC cxx_std_20)
if(WIN32)
    # Asio and Beast need the Windows version (Windows 10) and must not pull in the min/max macros.
    target_compile_definitions(DigitalTwinServerCore PUBLIC _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
# Boost.Asio: no deprecated interfaces, no automatic linking with the Boost libraries (header use only).
target_compile_definitions(DigitalTwinServerCore PUBLIC BOOST_ASIO_NO_DEPRECATED BOOST_ALL_NO_LIB)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 10 needs -fcoroutines for the C++20 coroutines of Asio; later versions accept it as well.
    target_compile_options(DigitalTwinServerCore PUBLIC -fcoroutines)
endif()
if(DT_BROKER_THREAD_CHECKS)
    target_compile_definitions(DigitalTwinServerCore PUBLIC DT_BROKER_THREAD_CHECKS=1)
else()
    target_compile_definitions(DigitalTwinServerCore PUBLIC $<$<CONFIG:Debug>:DT_BROKER_THREAD_CHECKS=1>)
endif()
target_link_libraries(DigitalTwinServerCore PUBLIC
        Threads::Threads
        boost::boost
        DigitalTwinLib
        DigitalTwinStore
        BackendCommunication
        PhysicalTwinCommunication
        CPSBaseLib
        sysmllib::sysmllib
        libpqxx::pqxx
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        nlohmann_json::nlohmann_json)
# PQconninfoParse is called directly, so libpq is linked explicitly where the Conan target exists (libpqxx pulls it in
# transitively as well); with a system libpq the libpqxx target brings it in.
if(TARGET PostgreSQL::PostgreSQL)
    target_link_libraries(DigitalTwinServerCore PUBLIC PostgreSQL::PostgreSQL)
endif()
# Drogon (with Trantor and jsoncpp) is only used inside ApiService.cpp; nothing in the headers refers to it. (The relay in
# front of it, Relay.cpp, is plain Boost.Asio.)
target_link_libraries(DigitalTwinServerCore PRIVATE Drogon::Drogon)
dt_server_compile_options(DigitalTwinServerCore)

# ---------------------------------------------------------------------------------------------------------------------
# Target 2: DigitalTwinServer (the executable)
# ---------------------------------------------------------------------------------------------------------------------
add_executable(DigitalTwinServer ${DT_SERVER_DIR}/src/main.cpp)
source_group(TREE ${DT_SERVER_DIR} FILES ${DT_SERVER_DIR}/src/main.cpp)
target_link_libraries(DigitalTwinServer PRIVATE DigitalTwinServerCore)
dt_server_compile_options(DigitalTwinServer)
# `cmake --install` (and `conan create` through package() of conanfile.py) puts the executable into bin/
install(TARGETS DigitalTwinServer RUNTIME DESTINATION bin)

# ---------------------------------------------------------------------------------------------------------------------
# Target 3: DigitalTwinServerTests (all tests of all modules in ONE executable)
# ---------------------------------------------------------------------------------------------------------------------
if(RUN_TESTS)
    # Tests of module Logging.
    set(DT_TEST_LOGGING
            TestLog.cpp
            TestRedact.cpp)
    list(TRANSFORM DT_TEST_LOGGING PREPEND ${DT_SERVER_DIR}/tests/Logging/)

    # Tests of module Config.
    set(DT_TEST_CONFIG
            ServerConfigTests.cpp)
    list(TRANSFORM DT_TEST_CONFIG PREPEND ${DT_SERVER_DIR}/tests/Config/)

    # Tests of module Payload.
    set(DT_TEST_PAYLOAD
            TimePointTests.cpp
            TwinPayloadsTests.cpp
            ValuesTests.cpp)
    list(TRANSFORM DT_TEST_PAYLOAD PREPEND ${DT_SERVER_DIR}/tests/Payload/)

    # Tests of module Auth (FakeLoginServer.h: scripted login server, also used by the Server tests).
    set(DT_TEST_AUTH
            FakeLoginServer.h
            TestAuthenticator.cpp
            TestLoginThrottle.cpp
            TestSysmlAuthenticator.cpp
            TestSysmlHttp.cpp)
    list(TRANSFORM DT_TEST_AUTH PREPEND ${DT_SERVER_DIR}/tests/Auth/)

    # Tests of module Hub.
    set(DT_TEST_HUB
            TestHub.cpp)
    list(TRANSFORM DT_TEST_HUB PREPEND ${DT_SERVER_DIR}/tests/Hub/)

    # Tests of module Broker: unit tests, PostgreSQL session store (database tests skip themselves without
    # DT_TEST_DATABASE_URL) and the integration tests against a real Broker over sockets (independent Paho client).
    set(DT_TEST_BROKER
            BrokerTestSupport.h
            IntegrationSupport.h
            PahoSupport.h
            TlsTestSupport.h
            TestProtocol.cpp
            TestLimits.cpp
            TestSessionStore.cpp
            TestCodec.cpp
            TestTopic.cpp
            TestSubscriptions.cpp
            TestTracker.cpp
            TestCombinedHeaders.cpp
            TestSessionOut.cpp
            TestClientSession.cpp
            TestBrokerHub.cpp
            TestBrokerCore.cpp
            TestThreadChecker.cpp
            TestPgSessionLogic.cpp
            TestPgSessionStore.cpp
            TestConnection.cpp
            TestTls.cpp
            TestBroker.cpp
            TestBrokerIntegration.cpp
            TestMqtt5Integration.cpp
            TestQosIntegration.cpp
            TestAuthIntegration.cpp
            TestTlsIntegration.cpp)
    list(TRANSFORM DT_TEST_BROKER PREPEND ${DT_SERVER_DIR}/tests/Broker/)

    # Tests of module Twin (FakeHttpServer.h, TwinTestSupport.h: fakes of the backend and of the HTTP server).
    set(DT_TEST_TWIN
            FakeHttpServer.h
            TwinTestSupport.h
            TestTwinBackend.cpp
            TestFacadeBackend.cpp
            TestFacadeApplicationKey.cpp
            TestTwinServiceUnits.cpp
            TestTwinService.cpp)
    list(TRANSFORM DT_TEST_TWIN PREPEND ${DT_SERVER_DIR}/tests/Twin/)

    # Tests of module Api: unit tests of the API and its integration tests (real service on 127.0.0.1, PostgreSQL when
    # DT_TEST_DATABASE_URL is set).
    set(DT_TEST_API
            ApiTestSupport.h
            TestModel.cpp
            TestSql.cpp
            TestBasicAuth.cpp
            TestApiError.cpp
            TestApiAuth.cpp
            TestApiDb.cpp
            TestApiShutdown.cpp
            TestApiLimits.cpp
            TestApiRelay.cpp
            TestApiStatic.cpp
            TestRequestHead.cpp
            TestHostLog.cpp
            TestDocs.cpp)
    list(TRANSFORM DT_TEST_API PREPEND ${DT_SERVER_DIR}/tests/Api/)

    # Tests of module Server: start-up sequence, twin flow against the REAL broker, whole broker with the PostgreSQL
    # session store (port of tests/session_db.rs), and the external server smoke test (DT_SMOKE_MQTT_PORT).
    set(DT_TEST_SERVER
            ServerTestSupport.h
            TestServerApp.cpp
            TestServerApi.cpp
            TestTwinFlowReal.cpp
            TestSessionDb.cpp
            TestExternalServer.cpp)
    list(TRANSFORM DT_TEST_SERVER PREPEND ${DT_SERVER_DIR}/tests/Server/)

    # main() of the test program: GTest, log level, curl initialised once.
    set(DT_TEST_MAIN ${DT_SERVER_DIR}/tests/TestMain.cpp)

    add_executable(DigitalTwinServerTests
            ${DT_TEST_MAIN}
            ${DT_TEST_LOGGING}
            ${DT_TEST_CONFIG}
            ${DT_TEST_PAYLOAD}
            ${DT_TEST_AUTH}
            ${DT_TEST_HUB}
            ${DT_TEST_BROKER}
            ${DT_TEST_TWIN}
            ${DT_TEST_API}
            ${DT_TEST_SERVER})
    source_group(TREE ${DT_SERVER_DIR} FILES
            ${DT_TEST_MAIN} ${DT_TEST_LOGGING} ${DT_TEST_CONFIG} ${DT_TEST_PAYLOAD} ${DT_TEST_AUTH} ${DT_TEST_HUB}
            ${DT_TEST_BROKER} ${DT_TEST_TWIN} ${DT_TEST_API} ${DT_TEST_SERVER})

    target_include_directories(DigitalTwinServerTests PRIVATE ${DT_SERVER_DIR}/tests)
    # GTest::gtest, not gtest_main: tests/TestMain.cpp has the main(). Paho is the independent MQTT client of the
    # integration tests.
    target_link_libraries(DigitalTwinServerTests PRIVATE
            DigitalTwinServerCore
            GTest::gtest
            paho-mqtt-cpp::paho-mqtt-cpp)
    target_compile_definitions(DigitalTwinServerTests PRIVATE
            # documents of the API, the Rust copies and the schema of the store (TestDocs, TestApiStatic, ...)
            DT_SERVER_DOCS_API_DIR="${DT_SERVER_DIR}/docs/api"
            DT_RUST_DOCS_API_DIR="${DT_SERVER_DIR}/../DTServerRust/docs/api"
            DT_STORE_SCHEMA_SQL="${DT_SERVER_DIR}/../DigitalTwinStore/sql/0001_schema.sql"
            # the embedded MQTT session schema must equal the one of the Rust server (the test skips itself if absent)
            DT_PG_RUST_SCHEMA_PATH="${DT_SERVER_DIR}/../DTServerRust/sql/0001_mqtt_session.sql"
            # certificates and other test data of the Rust server (TlsTestSupport.h, TestConnection, ...)
            DT_BROKER_TESTDATA_DIR="${DT_SERVER_DIR}/../DTServerRust/src/broker/testdata")
    dt_server_compile_options(DigitalTwinServerTests)

    # Every test is its own ctest entry and runs in a process of its own (`<exe> --gtest_filter=<Suite.Test>`): the REST
    # API (Drogon) can be started once per process, the facade backend has ONE session per process, and the tests bind
    # ports and share the process-wide log level and environment. The tests are listed when ctest starts (PRE_TEST),
    # so a new test needs no entry here. Names: DTServer.<Suite>.<Test>; run a module with `ctest -R DTServer.Api`.
    include(GoogleTest)
    gtest_discover_tests(DigitalTwinServerTests
            TEST_PREFIX DTServer.
            DISCOVERY_MODE PRE_TEST
            DISCOVERY_TIMEOUT 300
            PROPERTIES TIMEOUT 180)
endif()
