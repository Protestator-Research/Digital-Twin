cmake_minimum_required(VERSION 3.15)



qt_standard_project_setup()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC ON)

set(SOURCES src/Widgets/DigitalTwinMainWindow.cpp
        src/Widgets/DigitalTwinMainWindow.h
        src/main.cpp
        src/Widgets/Dialogs/SettingsDialog.cpp
        src/Widgets/Dialogs/SettingsDialog.h
        src/Models/DigitalTwinClientSettings.cpp
        src/Models/DigitalTwinClientSettings.h
        resources/Resources.qrc
        src/Models/MainWindowStatus.h
        src/Models/MainWindowModel.cpp
        src/Models/MainWindowModel.h
        src/Widgets/TreeViewModels/ProjectTreeViewModel.cpp
        src/Widgets/TreeViewModels/ProjectTreeViewModel.h
        src/Widgets/TreeViewModels/ProjectTreeViewItem.cpp
        src/Widgets/TreeViewModels/ProjectTreeViewItem.h
        src/Widgets/DigitalTwinTabWidget/DigitalTwinTabWidget.cpp
        src/Widgets/DigitalTwinTabWidget/DigitalTwinTabWidget.h
        src/Models/Markdown/MarkdownParser.cpp
        src/Models/Markdown/MarkdownParser.h
        src/Widgets/DigitalTwinTabWidget/TabContentWidget.cpp
        src/Widgets/DigitalTwinTabWidget/TabContentWidget.h
        src/Widgets/TreeViewModels/VariableViewModel.h
        src/Widgets/TreeViewModels/VariableViewModel.cpp
        src/Widgets/TreeViewModels/VariableViewModelItem.h
        src/Widgets/TreeViewModels/VariableViewModelItem.cpp
        src/Widgets/UploadProjectFileToBackend.cpp
        src/Widgets/UploadProjectFileToBackend.h
        src/Models/Markdown/CommonmarkParser/blocks.c
        src/Models/Markdown/CommonmarkParser/buffer.c
        src/Models/Markdown/CommonmarkParser/buffer.h
        src/Models/Markdown/CommonmarkParser/chunk.h
        src/Models/Markdown/CommonmarkParser/cmark.c
        src/Models/Markdown/CommonmarkParser/cmark.h
        src/Models/Markdown/CommonmarkParser/cmark_ctype.c
        src/Models/Markdown/CommonmarkParser/cmark_ctype.h
        src/Models/Markdown/CommonmarkParser/commonmark.c
        src/Models/Markdown/CommonmarkParser/houdini.h
        src/Models/Markdown/CommonmarkParser/houdini_href_e.c
        src/Models/Markdown/CommonmarkParser/houdini_html_e.c
        src/Models/Markdown/CommonmarkParser/houdini_html_u.c
        src/Models/Markdown/CommonmarkParser/html.c
        src/Models/Markdown/CommonmarkParser/inlines.c
        src/Models/Markdown/CommonmarkParser/inlines.h
        src/Models/Markdown/CommonmarkParser/iterator.c
        src/Models/Markdown/CommonmarkParser/iterator.h
        src/Models/Markdown/CommonmarkParser/latex.c
        src/Models/Markdown/CommonmarkParser/man.c
        src/Models/Markdown/CommonmarkParser/node.c
        src/Models/Markdown/CommonmarkParser/node.h
        src/Models/Markdown/CommonmarkParser/parser.h
        src/Models/Markdown/CommonmarkParser/references.c
        src/Models/Markdown/CommonmarkParser/references.h
        src/Models/Markdown/CommonmarkParser/render.c
        src/Models/Markdown/CommonmarkParser/render.h
        src/Models/Markdown/CommonmarkParser/scanners.c
        src/Models/Markdown/CommonmarkParser/scanners.h
        src/Models/Markdown/CommonmarkParser/utf8.c
        src/Models/Markdown/CommonmarkParser/utf8.h
        src/Models/Markdown/CommonmarkParser/xml.c
        src/Widgets/Dialogs/CreateProjectDialog.cpp
        src/Widgets/Dialogs/CreateProjectDialog.h
        src/Models/MqttConnectionThread.cpp
        src/Models/MqttConnectionThread.h
        src/Models/MqttTlsSupport.cpp
        src/Models/MqttTlsSupport.h
        src/Models/VariableHistory.cpp
        src/Models/VariableHistory.h
        src/Models/VariableHistoryTableModel.cpp
        src/Models/VariableHistoryTableModel.h
        ui/DigitalTwinTabWidget.ui
        ui/SettingsDialog.ui
        ui/DigitalTwinMainWindow.ui
        ui/TabContentWidget.ui
        ui/UploadProjectFileToBackend.ui
        ui/CreateProjectDialog.ui)

qt_wrap_ui(SOURCES ui/DigitalTwinTabWidget.ui
         ui/SettingsDialog.ui
         ui/DigitalTwinMainWindow.ui
         ui/TabContentWidget.ui
         ui/UploadProjectFileToBackend.ui
         ui/CreateProjectDialog.ui)

add_executable(DigitalTwinClient ${SOURCES})



target_include_directories(DigitalTwinClient PUBLIC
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
        Qt::Widgets
        Qt::Network
        Qt::Charts
        paho-mqtt-cpp::paho-mqtt-cpp
        md4c::md4c
        sysmllib::sysmllib)

if(WIN32)
    # the roots of the Windows certificate store, see MqttTlsSupport.cpp
    target_link_libraries(DigitalTwinClient PRIVATE crypt32)
endif()

if (!UNIX)
set_target_properties(DigitalTwinClient PROPERTIES
        WIN32_EXECUTABLE ON
        MACOSX_BUNDLE ON
)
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
