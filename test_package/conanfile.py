from conan import ConanFile
from conan.tools.build import can_run
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
import os


class McpCppTest(ConanFile):
    settings = "os", "arch", "compiler", "build_type"
    test_type = "explicit"

    def requirements(self):
        self.requires(self.tested_reference_str)

    def layout(self):
        cmake_layout(self)

    def generate(self):
        CMakeDeps(self).generate()
        tc = CMakeToolchain(self)
        tc.variables["TEST_WITH_HTTP"] = bool(self.dependencies["mcp-cpp"].options.with_http)
        tc.variables["TEST_WITH_HTTP_MTLS"] = bool(
            self.dependencies["mcp-cpp"].options.with_http_mtls)
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def test(self):
        if can_run(self):
            executable = os.path.join(self.cpp.build.bindir, "mcp_consumer")
            self.run(executable, env="conanrun")
