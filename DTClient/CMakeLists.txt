cmake_minimum_required(VERSION 3.15)



qt_standard_project_setup()

set(CMAKE_AUTOMOC ON)

# Logic without a user interface (also compiled into the tests, see tests/CMakeLists.txt).
set(DT_CLIENT_LOGIC_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Models/DigitalTwinClientSettings.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Models/MqttConnectionThread.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Models/MqttTlsSupport.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Models/VariableHistory.cpp)

# The classes that the QML user interface binds to (see src/Quick/ and qml/).
set(DT_CLIENT_QUICK_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/AppController.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/ExportService.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/Format.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/NoticeModel.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/ProjectListModel.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/SampleChartItem.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/SampleTableModel.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/SettingsController.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/TwinSessionModel.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick/VariableTreeModel.cpp)

set(DT_CLIENT_QUICK_HEADERS
        src/Quick/AppController.h
        src/Quick/ExportService.h
        src/Quick/Format.h
        src/Quick/NoticeModel.h
        src/Quick/ProjectListModel.h
        src/Quick/SampleChartItem.h
        src/Quick/SampleTableModel.h
        src/Quick/SettingsController.h
        src/Quick/TimeRange.h
        src/Quick/TwinSessionModel.h
        src/Quick/VariableTreeModel.h)

# The QML files of the module DigitalTwin.Client (all in qml/, at the root of the module). Add new files here.
set(DT_QML_FILES
        qml/AppButton.qml
        qml/AppCheckBox.qml
        qml/AppComboBox.qml
        qml/AppScrollBar.qml
        qml/AppTextField.qml
        qml/EmptyState.qml
        qml/FieldSet.qml
        qml/Icon.qml
        qml/LabeledField.qml
        qml/Main.qml
        qml/NodeDetail.qml
        qml/NodeSamples.qml
        qml/NoticeList.qml
        qml/PasswordField.qml
        qml/Prefs.qml
        qml/ProjectTree.qml
        qml/SampleChart.qml
        qml/SampleTable.qml
        qml/SettingsDialog.qml
        qml/ShadowRect.qml
        qml/StatusBar.qml
        qml/Theme.qml
        qml/TimeRangeBar.qml
        qml/TopBar.qml
        qml/TreeNav.qml
        qml/TwinBanner.qml
        qml/TwinTabBar.qml
        qml/TwinView.qml
        qml/VariableTree.qml)
# QML files that define a singleton (pragma Singleton) have to be listed here as well.
set(DT_QML_SINGLETONS
        qml/Prefs.qml
        qml/Theme.qml
        qml/TreeNav.qml)

# qt_add_executable (not add_executable): with a static Qt its finalizer links the static QML plugins that the QML
# files import (QtQuick, QtQuick.Controls, ...); with a shared Qt it changes nothing.
qt_add_executable(DigitalTwinClient
        src/main.cpp
        src/Models/DigitalTwinClientSettings.h
        src/Models/MqttConnectionThread.h
        src/Models/MqttTlsSupport.h
        src/Models/VariableHistory.h
        ${DT_CLIENT_LOGIC_SOURCES}
        ${DT_CLIENT_QUICK_SOURCES}
        ${DT_CLIENT_QUICK_HEADERS})

foreach(_qml IN LISTS DT_QML_FILES)
    get_filename_component(_name "${_qml}" NAME)
    set_source_files_properties(${_qml} PROPERTIES QT_RESOURCE_ALIAS "${_name}")
endforeach()
foreach(_qml IN LISTS DT_QML_SINGLETONS)
    set_source_files_properties(${_qml} PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
endforeach()

# loadFromModule("DigitalTwin.Client", "Main") finds qml/Main.qml. The resource prefix is :/qt/qml/ (the default of Qt 6.5+).
qt_policy(SET QTP0001 NEW)
# NO_GENERATE_QTCONF: the rule for the generated qt.conf depends on the target DigitalTwinClient_qmlimportscan. With the
# Qt package from Conan nothing creates that target (CMakeDeps does not register Qt's QML finalizers on Qt6::Qml), so
# make stops with "no rule to make target". The client does not need the file: its QML files are compiled in.
qt_add_qml_module(DigitalTwinClient
        URI DigitalTwin.Client
        VERSION 1.0
        NO_GENERATE_QTCONF
        QML_FILES ${DT_QML_FILES})

target_include_directories(DigitalTwinClient PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/Quick
        ../BackendCommunicationService/src/
        ../DigitalTwinLib/src/
        ../PhysicalTwinCommunicationService/src/
        ../CpsBaseLib/src
        "${CMAKE_CURRENT_BINARY_DIR}/")

target_link_libraries(DigitalTwinClient PUBLIC
        BackendCommunication
        DigitalTwinLib
        PhysicalTwinCommunication
        CPSBaseLib
        Qt::Core
        Qt::Gui
        Qt::Network
        Qt::Qml
        Qt::Quick
        Qt::QuickControls2
        Qt::Concurrent
        paho-mqtt-cpp::paho-mqtt-cpp
        nlohmann_json::nlohmann_json
        sysmllib::sysmllib)

if(WIN32)
    # the roots of the Windows certificate store, see MqttTlsSupport.cpp
    target_link_libraries(DigitalTwinClient PRIVATE crypt32)
endif()

if(WIN32 OR APPLE)
    # a GUI application: no console window on Windows, an application bundle on macOS.
    # Debug output: set QT_FORCE_STDERR_LOGGING=1 and start it from a console (Windows), or use the debugger.
    set_target_properties(DigitalTwinClient PROPERTIES
            WIN32_EXECUTABLE ON
            MACOSX_BUNDLE ON)
endif()

file(GLOB_RECURSE _source_list *.cpp* *.h* *.hpp*)
foreach(_source IN ITEMS ${_source_list})
    get_filename_component(_source_path "${_source}" PATH)
    string(REPLACE "${CMAKE_SOURCE_DIR}" "" _group_path "${_source_path}")
    string(REPLACE "/" "\\" _group_path "${_group_path}")
    source_group("${_group_path}" FILES "${_source}")
endforeach()


if(MSVC)
    target_compile_options(DigitalTwinClient PRIVATE /W4 /WX- /bigobj)
elseif (UNIX AND NOT APPLE)
    target_compile_options(DigitalTwinClient PRIVATE -Wall -Wextra -Wpedantic -Werror)
else ()
    target_compile_options(DigitalTwinClient PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

if(RUN_TESTS)
    add_subdirectory(tests)
endif()
