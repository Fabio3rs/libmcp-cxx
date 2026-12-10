from conan import ConanFile
from conan.tools.build import check_min_cppstd
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy
import os


class McpCppConan(ConanFile):
    """Local prototype recipe; choose the final name/license before publishing."""

    name = "mcp-cpp"
    version = "0.1.0"
    package_type = "library"
    description = "C++23 typed tools and MCP server prototypes"
    settings = "os", "arch", "compiler", "build_type"
    options = {"shared": [True, False], "fPIC": [True, False], "with_http": [True, False]}
    default_options = {"shared": False, "fPIC": True, "with_http": False}
    exports_sources = (
        "CMakeLists.txt", "cmake/*", "include/*", "src/*",
        "README.md", "NOTICE.md", "LICENSE*",
    )

    def config_options(self):
        if self.settings.os == "Windows":
            self.options.rm_safe("fPIC")

    def configure(self):
        if self.options.shared:
            self.options.rm_safe("fPIC")

    def requirements(self):
        self.requires("nlohmann_json/3.12.0", transitive_headers=True)
        if self.options.with_http:
            self.requires("cpp-httplib/0.20.1", transitive_headers=True, transitive_libs=True)

    def validate(self):
        if self.settings.compiler.get_safe("cppstd"):
            check_min_cppstd(self, 23)

    def layout(self):
        cmake_layout(self)

    def generate(self):
        CMakeDeps(self).generate()
        tc = CMakeToolchain(self)
        tc.variables["MCP_BUILD_SHARED"] = bool(self.options.shared)
        tc.variables["MCP_ENABLE_HTTP"] = bool(self.options.with_http)
        tc.variables["MCP_BUILD_EXAMPLES"] = False
        tc.variables["MCP_BUILD_TESTS"] = False
        tc.variables["MCP_INSTALL"] = True
        tc.variables["MCP_FETCH_DEPENDENCIES"] = False
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def package(self):
        CMake(self).install()
        for pattern in ("LICENSE*", "NOTICE.md"):
            copy(self, pattern, src=self.source_folder,
                 dst=os.path.join(self.package_folder, "licenses"))

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "mcp_cpp")

        core = self.cpp_info.components["core"]
        core.libs = ["mcp_core"]
        core.requires = ["nlohmann_json::nlohmann_json"]
        core.set_property("cmake_target_name", "mcp::core")
        core.set_property("pkg_config_name", "mcp-core")
        if self.settings.os in ("Linux", "FreeBSD"):
            core.system_libs = ["pthread"]

        stdio = self.cpp_info.components["stdio"]
        stdio.libs = ["mcp_stdio"]
        stdio.requires = ["core"]
        stdio.set_property("cmake_target_name", "mcp::stdio")
        stdio.set_property("pkg_config_name", "mcp-stdio")

        if self.options.with_http:
            http = self.cpp_info.components["http"]
            http.libs = ["mcp_http"]
            http.requires = ["core", "cpp-httplib::cpp-httplib"]
            http.set_property("cmake_target_name", "mcp::http")
            http.set_property("pkg_config_name", "mcp-http")
            if self.settings.os == "Windows":
                http.system_libs = ["ws2_32", "bcrypt"]
            if self.options.shared:
                http.defines = ["MCP_HTTP_SHARED"]

        if self.options.shared:
            core.defines = ["MCP_CORE_SHARED"]
            stdio.defines = ["MCP_STDIO_SHARED"]
