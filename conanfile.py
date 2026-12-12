from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.build import check_min_cppstd
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy
import os
import re


class McpCppConan(ConanFile):
    """Local recipe for the experimental MCP SDK."""

    name = "mcp-cpp"
    version = "0.1.0"
    package_type = "library"
    license = "MIT"
    description = "C++23 typed tools and MCP server prototypes"
    settings = "os", "arch", "compiler", "build_type"
    options = {"shared": [True, False], "fPIC": [True, False], "with_http": [True, False],
               "with_http_mtls": [True, False],
               "http_windows_target": ["ANY"]}
    default_options = {"shared": False, "fPIC": True, "with_http": False,
                       "with_http_mtls": False,
                       "http_windows_target": "0x0A00"}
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
        if self.settings.os != "Windows" or not self.options.with_http:
            self.options.rm_safe("http_windows_target")
        if self.options.with_http:
            self.options["cpp-httplib"].with_openssl = bool(self.options.with_http_mtls)

    def requirements(self):
        self.requires("nlohmann_json/3.12.0", transitive_headers=True)
        if self.options.with_http:
            self.requires("cpp-httplib/0.65.0", transitive_headers=True, transitive_libs=True)
            if self.options.with_http_mtls:
                self.requires("openssl/[>=3 <4]", transitive_headers=True, transitive_libs=True)

    def validate(self):
        if self.options.with_http_mtls and not self.options.with_http:
            raise ConanInvalidConfiguration("with_http_mtls requires with_http")
        if self.options.with_http:
            backend = self.dependencies["cpp-httplib"].options
            if (bool(backend.with_openssl) != bool(self.options.with_http_mtls)
                    or backend.get_safe("with_mbedtls", False)
                    or backend.get_safe("with_wolfssl", False)):
                raise ConanInvalidConfiguration("cpp-httplib TLS options must match with_http_mtls")
        if self.settings.compiler.get_safe("cppstd"):
            check_min_cppstd(self, 23)
        target = self.options.get_safe("http_windows_target")
        if target is not None and (not re.fullmatch(r"0[xX][0-9a-fA-F]{4}", str(target))
                                   or int(str(target), 16) < 0x0A00):
            raise ConanInvalidConfiguration("http_windows_target must be hexadecimal and at least 0x0A00")

    def layout(self):
        cmake_layout(self)

    def generate(self):
        CMakeDeps(self).generate()
        tc = CMakeToolchain(self)
        tc.variables["MCP_BUILD_SHARED"] = bool(self.options.shared)
        tc.variables["MCP_ENABLE_HTTP"] = bool(self.options.with_http)
        tc.variables["MCP_ENABLE_HTTP_MTLS"] = bool(self.options.with_http_mtls)
        tc.variables["MCP_BUILD_EXAMPLES"] = False
        tc.variables["MCP_BUILD_TESTS"] = False
        tc.variables["MCP_INSTALL"] = True
        tc.variables["MCP_FETCH_DEPENDENCIES"] = False
        if self.settings.os == "Windows" and self.options.with_http:
            tc.variables["MCP_HTTP_WINDOWS_TARGET"] = str(self.options.http_windows_target)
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
        elif self.settings.os == "Windows":
            core.system_libs = ["bcrypt"]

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
            if self.options.with_http_mtls:
                http.requires.extend(["openssl::ssl", "openssl::crypto"])
                http.defines.extend(["MCP_HTTP_MTLS", "CPPHTTPLIB_OPENSSL_SUPPORT"])
            if self.settings.os == "Windows":
                http.system_libs = ["ws2_32"]
                if self.options.with_http_mtls:
                    http.system_libs.append("crypt32")
                target = str(self.options.http_windows_target)
                http.defines.extend([
                    "WIN32_LEAN_AND_MEAN", "NOMINMAX",
                    f"_WIN32_WINNT={target}", f"WINVER={target}",
                ])
            if self.options.shared:
                http.defines.append("MCP_HTTP_SHARED")

        if self.options.shared:
            core.defines = ["MCP_CORE_SHARED"]
            stdio.defines = ["MCP_STDIO_SHARED"]
