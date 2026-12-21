# Tests of the client: the parsers and the logic below the user interface (no server, no display needed).
# The sources of the client that they need are compiled into the test program (the client is an executable).
file(GLOB COMMONMARK_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/../src/Models/Markdown/CommonmarkParser/*.c)
# main.c is the command line tool of cmark and would replace the main of the test runner.
list(FILTER COMMONMARK_SOURCES EXCLUDE REGEX "/main\\.c$")

add_executable(DigitalTwinClientTests
        TestMarkdown.cpp
        TestClientSettings.cpp
        TestMqttTlsSupport.cpp
        TestVariableHistory.cpp
        TestUpdateResultFilter.cpp
        TestQuick.cpp
        ${DT_CLIENT_LOGIC_SOURCES}
        ${DT_CLIENT_QUICK_SOURCES}
        ../src/Models/Markdown/MarkdownParser.cpp
        ${COMMONMARK_SOURCES})

# The history, the models and the controllers are QObjects.
set_target_properties(DigitalTwinClientTests PROPERTIES AUTOMOC ON)

target_include_directories(DigitalTwinClientTests PRIVATE
        ../src/Quick
        ../src/Models/Markdown
        ../../BackendCommunicationService/src/
        ../../DigitalTwinLib/src/
        ../../PhysicalTwinCommunicationService/src
        ../../CpsBaseLib/src)

target_compile_definitions(DigitalTwinClientTests PRIVATE
        DT_MARKDOWN_DIR="${CMAKE_SOURCE_DIR}/Markdownfiles")

target_link_libraries(DigitalTwinClientTests PRIVATE
        GTest::gtest_main
        Qt::Core
        Qt::Gui
        Qt::Network
        Qt::Qml
        Qt::Quick
        Qt::Concurrent
        Qt::Test
        PhysicalTwinCommunication
        DigitalTwinLib
        BackendCommunication
        CPSBaseLib
        paho-mqtt-cpp::paho-mqtt-cpp
        nlohmann_json::nlohmann_json
        sysmllib::sysmllib)

add_test(NAME DigitalTwinClientTests COMMAND DigitalTwinClientTests)
# Qt has to find no display: the tests create their application object on the "offscreen" platform themselves.

if(WIN32)
    target_link_libraries(DigitalTwinClientTests PRIVATE crypt32)
endif()
