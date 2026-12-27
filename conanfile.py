from conan import ConanFile
from conan.tools.cmake import CMakeToolchain, CMake, cmake_layout, CMakeDeps
from conan.tools.env import Environment
from conan.tools.apple import XcodeDeps
import os
from sys import platform


class CppDigitalTwinRecipe(ConanFile):
    name = "digitaltwin"
    package_type = "application"

    # Optional metadata
    license = "<Put the package license here>"
    author = "Moritz Herzog <herzogm@rptu.de>"
    url = "<Package recipe repository url here, for issues about the package>"
    description = "<Description of digitaltwin package here>"
    topics = ("<Put some tag here>", "<here>", "<and here>")

    # Binary configuration
    settings = "os", "compiler", "build_type", "arch"
    options = {"shared": [True, False], "fPIC": [True, False], "server_only": [True, False]}
    default_options = {"shared": True, "fPIC": True, "server_only": False}

    # Sources are located in the same place as this recipe, copy them to the recipe
    exports_sources = "CMakeLists.txt", "CppDigitalTwin/*"

    def requirements(self):
        self.requires("boost/[>=1.86.0 <2]", force = True)
        self.requires("libcurl/[>=8.4.0 <9]")
        self.requires("nlohmann_json/[>=3.11.3 <4]")
        self.requires("paho-mqtt-cpp/1.6.0")
        self.requires("date/3.0.5")
        self.requires("sysmllib/2611.1")
        self.requires("openssl/3.6.5")
        self.requires("libpqxx/8.0.2")
        self.requires("drogon/1.9.14")


        if not self.options.server_only and self.settings.os == "Linux":
            self.requires("qt/6.12.0")

    def config_options(self):
        if self.settings.os == "Windows":
            del self.options.fPIC

    def configure(self):
        # Qt is only needed for the client, so its options are only set when the client is built on Linux.
        qt_client = self.settings.os == "Linux" and not self.options.server_only

        if self.options.shared:
            #self.options.rm_safe("fPIC")
            self.options["boost/*"].shared = True
            self.options["gtest/*"].shared = True
            self.options["libcurl/*"].shared = True
            self.options["nlohmann_json/*"].shared = True
            self.options["date/*"].shared = True
            self.options["sysmllib/*"].shared=True

            if qt_client:
                self.options["qt/*"].shared = True

        else:
            self.options["boost/*"].shared = False
            self.options["gtest/*"].shared = False
            self.options["libcurl/*"].shared = False
            self.options["nlohmann_json/*"].shared = False
            self.options["date/*"].shared = False
            self.options["sysmllib/*"].shared=False

            if qt_client:
                self.options["qt/*"].shared = False

        if qt_client:
            # The client is a Qt Quick application: Qt Qml, Quick, Quick Controls 2, Quick Dialogs 2, Quick Shapes and
            # Quick Effects (MultiEffect) all come from qtdeclarative, which needs qtshadertools for the effects.
            # Concurrent and Test are part of qtbase. QtCharts and Widgets are no longer used.
            # Option names of the conan-center recipe; not verified against the recipe (it is not in the local cache).
            self.options["qt/*"].qtdeclarative = True
            self.options["qt/*"].qtshadertools = True
            self.options["qt/*"].qtcharts = False
            # Qt's PostgreSQL SQL plugin links the static libpq.a without
            # libpgcommon/libpgport/gssapi and fails to link. The project talks
            # to PostgreSQL via libpqxx, so the Qt driver is not needed.
            self.options["qt/*"].with_pq = False

    
    def layout(self):
        # Keep server-only builds apart from full builds (build/server/<build_type>, preset conan-server-<build_type>).
        if self.options.server_only:
            self.folders.build_folder_vars = ["const.server"]
        cmake_layout(self)

    def generate(self):
        deps = CMakeDeps(self)
        deps.generate()
        tc = CMakeToolchain(self)
        tc.cache_variables["DT_BUILD_CLIENT"] = not bool(self.options.server_only)
        # also for a plain `cmake -DCMAKE_TOOLCHAIN_FILE=...` configure (variables end up in conan_toolchain.cmake)
        tc.variables["DT_BUILD_CLIENT"] = not bool(self.options.server_only)
        tc.user_presets_path = 'CMakePresets.json'
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def build_requirements(self):
        self.tool_requires("cmake/[>=3.30.0 <5]")
        self.test_requires("gtest/[>=1.14.0 <2]")

    def test(self):
        cmd = os.path.join(self.cpp.build.bindir, "CppDigitalTwin/CpsBaseLib/tests/CpsBaseLibTests")
        self.run(cmd, env="conanrun")

    def package(self):
        cmake = CMake(self)
        cmake.install()

    

    
