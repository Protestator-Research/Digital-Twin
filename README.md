[toc]

# Digital Twin

## Structure


## Getting started
### Conan
What is conan? Conan is a C++ package manager allowing us to change packages and also allows to install multible versions of one Package.
 1. Install conan. See therefore conan.io
 2. Create build folder within your source folder ```mkdir build && cd build```
 3. Install packages ```conan install .. -s build_type=Debug```
 4. Generate all build files from conan with your first build. ```conan build .. -s build_type=Debug```

### Server-only build
Builds without the Qt client, so Qt is not needed. The output goes to `build/server/<build_type>`. Run from `build/`:
```
conan install .. -o "&:server_only=True" --build missing
conan build .. -o "&:server_only=True"
```
Add `-s build_type=Debug` to both commands for a debug build, as above.



## Qt client (`DTClient`)

`DigitalTwinClient` is a Qt Quick (QML) application that shows the projects and digital twins of a backend: a project
tree, one tab per open twin, the variable tree with the latest values, and a chart and a table of the recorded samples
(PNG and CSV export). The model tree comes from the REST backend, the values from MQTT. The look follows `DTClientUI`.

 - Qt 6 modules to build: Core, Gui, Network, Qml, Quick, QuickControls2, Concurrent (Test for the tests).
 - QML modules used at runtime (part of qtdeclarative): QtQuick.Controls (Basic style), QtQuick.Layouts,
   QtQuick.Shapes, QtQuick.Dialogs, QtQuick.Effects, QtCore.
 - Build: `cmake -S . -B build` (with the Conan toolchain, see above), then
   `cmake --build build --target DigitalTwinClient`. Run `build/out/DigitalTwinClient` (`DigitalTwinClient.exe` on
   Windows; the Qt and Conan runtime libraries have to be found, e.g. via `conanrun.bat` / `conanrun.sh`).
   Tests: `DigitalTwinClientTests`; QML lint: target `DigitalTwinClient_qmllint`.
 - Debug output on Windows (the executable has no console): start it from a console with `QT_FORCE_STDERR_LOGGING=1`.
 - Settings (server, ports, MQTT, TLS) are stored in the INI file `config.ini` in the application data folder
   (`QStandardPaths::AppDataLocation`, organisation "Working Group Cyber Physical Systems", application "Digital Twin
   Client"): `%APPDATA%\Working Group Cyber Physical Systems\Digital Twin Client\config.ini` on Windows,
   `~/.local/share/Working Group Cyber Physical Systems/Digital Twin Client/config.ini` on Linux (the location of
   the application data folder on macOS is chosen by Qt). The theme (light / dark) is kept in `ui.ini` in the same
   folder. Passwords are stored in `config.ini` in plain text, so protect the folder.
 - Not available in this client for now: uploading Markdown/SysML files and creating projects.

# Digital Twin Models for Testing

In this project are also multible SysMLv2 Models for the creation of the Digital Twin. The Models are stored in the following Files:

 - [Original Testing Project](Markdownfiles/DTTester4Project.md)
 - [Functional DT Project](Markdownfiles/DT4Airbag.md)
 - [AI Thread Protected DT](Markdownfiles/SecuredDT.md)
