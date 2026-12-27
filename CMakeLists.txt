cmake_minimum_required(VERSION 3.15)

project(DigitalTwin CXX C)

option(DT_BUILD_CLIENT "Build the Qt client" ON)
option(DT_BUILD_TESTS "Build the C++ tests" ON)
option(RUN_TESTS "Build the tests" ON)
option(DT_BUILD_SERVER "Build the C++ server" ON)

if(DT_BUILD_CLIENT)
    if(APPLE)
        list(APPEND CMAKE_PREFIX_PATH "~/Qt/6.12.0/macos/")
    endif(APPLE)
    if(WIN32)
       list(APPEND CMAKE_PREFIX_PATH "C:/Qt/6.12.0/msvc2022_64")
    endif(WIN32)
endif()

# The library CMakeLists add their tests/ subdirectory on RUN_TESTS, so DT_BUILD_TESTS=OFF switches it off here.
if(NOT DT_BUILD_TESTS)
    set(RUN_TESTS OFF)
endif()

message(STATUS "Digital Twin: client ${DT_BUILD_CLIENT}, server ${DT_BUILD_SERVER}, tests ${RUN_TESTS}")

find_package(nlohmann_json REQUIRED)
find_package(Boost REQUIRED)
find_package(date REQUIRED)
find_package(sysmllib REQUIRED)
if(DT_BUILD_TESTS)
    find_package(GTest REQUIRED)
endif()
find_package(CURL REQUIRED)
find_package(antlr4-runtime REQUIRED)
find_package(PahoMqttCpp REQUIRED)
find_package(libpqxx REQUIRED)
find_package(OpenSSL REQUIRED)
if(DT_BUILD_SERVER)
    find_package(Drogon REQUIRED)
endif()
if(DT_BUILD_CLIENT)
    # Not REQUIRED, so that the error can name the ways to build without Qt. CMake still warns with its own reason.
    find_package(Qt6 COMPONENTS Core Gui Network Qml Quick QuickControls2 Concurrent Test)
    if(NOT Qt6_FOUND)
        message(FATAL_ERROR "Qt6 was not found, but the client needs it (see the warning above). ${Qt6_NOT_FOUND_MESSAGE}\n"
            "To build without the client, use the Conan option -o \"&:server_only=True\" "
            "or the CMake option -DDT_BUILD_CLIENT=OFF.")
    endif()
endif()
find_package(Threads REQUIRED)

include(CMakeDependentOption)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/out) 
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/out) 
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/out)


# Top level, so that `ctest --test-dir build/Debug` finds the tests of all subdirectories.
if(RUN_TESTS)
    enable_testing()
endif()

add_subdirectory(./CpsBaseLib)
add_subdirectory(./BackendCommunicationService)
add_subdirectory(./DigitalTwinLib)
add_subdirectory(./DigitalTwinStore)
if(DT_BUILD_SERVER)
    add_subdirectory(./DTServer)
endif()
add_subdirectory(./PhysicalTwinCommunicationService)
if(DT_BUILD_CLIENT)
    add_subdirectory(./DTClient)
endif()
