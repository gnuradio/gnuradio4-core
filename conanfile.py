"""
Conanfile for gnuradio4
"""

from conan import ConanFile
from conan.tools.build import can_run
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout


class GNURadio4Core(ConanFile):
    name = "gnuradio4-core"
    settings = "os", "arch", "compiler", "build_type"
    generators = "CMakeDeps"
    exports_sources = "*", "!build/**", "!.git/**", "!CMakeUserPresets.json"

    def _skip_tests(self):
        return self.conf.get("tools.build:skip_test", default=False, check_type=bool)

    def requirements(self):
        is_emscripten = self.settings.os == "Emscripten"
        if not is_emscripten:
            self.requires("vir-simd/[^0.4.4]")
        self.requires("magic_enum/[^0.9.3]")
        if not self._skip_tests() and not is_emscripten:
            self.requires("boost-ext-ut/[^2.3.1]", visible=False)
            self.requires("cpp-httplib/[^0.61.0]", visible=False)

    def generate(self):
        toolchain = CMakeToolchain(self)
        toolchain.cache_variables["ENABLE_EXAMPLES"] = False
        toolchain.cache_variables["ENABLE_TESTING"] = not self._skip_tests()
        toolchain.generate()

    def layout(self):
        cmake_layout(self)

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()
        if can_run(self):
            cmake.test()

    def package(self):
        cmake = CMake(self)
        cmake.install()

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "gnuradio4")

        components = self.cpp_info.components

        components["options"].set_property(
            "cmake_target_name", "gnuradio4::gnuradio-options"
        )
        if self.settings.compiler == "msvc":
            components["options"].cxxflags = [
                "/Zc:preprocessor",
                "/Zc:__cplusplus",
                "/bigobj",
                "/utf-8",
                "/external:W0",
                "/external:env:INCLUDE",
                "/vmg",
            ]
            components["options"].defines = [
                "_CRT_SECURE_NO_WARNINGS",
                "_SILENCE_CXX20_OLD_SHARED_PTR_ATOMIC_SUPPORT_DEPRECATION_WARNING",
            ]

        components["vir"].set_property("cmake_target_name", "gnuradio4::vir")
        if self.settings.os != "Emscripten":
            components["vir"].requires = ["vir-simd::vir-simd"]
        if self.settings.compiler == "msvc":
            components["vir"].defines = ["NOMINMAX"]

        components["meta"].set_property("cmake_target_name", "gnuradio4::gnuradio-meta")
        components["meta"].includedirs = ["include"]
        components["meta"].requires = ["options", "vir"]

        components["shared-state"].set_property(
            "cmake_target_name", "gnuradio4::gnuradio-shared-state"
        )
        components["shared-state"].includedirs = ["include"]
        components["shared-state"].libs = ["gnuradio-shared-state"]

        components["core"].set_property("cmake_target_name", "gnuradio4::gnuradio-core")
        components["core"].includedirs = ["include"]
        components["core"].libs = ["gnuradio-core"]
        components["core"].requires = [
            "options",
            "meta",
            "shared-state",
            "magic_enum::magic_enum",
            "vir",
        ]

        components["blocklib-core"].set_property(
            "cmake_target_name", "gnuradio4::gnuradio-blocklib-core"
        )
        components["blocklib-core"].includedirs = ["include"]
        components["blocklib-core"].libs = ["gnuradio-blocklib-core"]
        components["blocklib-core"].requires = ["core"]

        if self.settings.os != "Emscripten":
            components["plugin"].set_property(
                "cmake_target_name", "gnuradio4::gnuradio-plugin"
            )
            components["plugin"].includedirs = ["include"]
            components["plugin"].libs = ["gnuradio-plugin"]
            components["plugin"].requires = ["options", "core", "blocklib-core"]
