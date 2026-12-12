include(CMakePackageConfigHelpers)

set(_mcp_cmake_destination "${CMAKE_INSTALL_LIBDIR}/cmake/mcp_cpp")
set(_mcp_components core stdio)
if(MCP_ENABLE_MODULES)
  list(APPEND _mcp_components module)
endif()
foreach(_component IN LISTS _mcp_components)
  set(_mcp_module_files)
  set(_mcp_module_metadata)
  if(_component STREQUAL "module")
    set(_mcp_module_files FILE_SET CXX_MODULES
      DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/mcp/modules")
    set(_mcp_module_metadata CXX_MODULES_DIRECTORY modules)
  endif()
  install(TARGETS mcp_${_component} EXPORT mcp_cpp_${_component}_targets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    ${_mcp_module_files})
  install(EXPORT mcp_cpp_${_component}_targets
    FILE mcp_cpp_${_component}_targets.cmake
    NAMESPACE mcp:: DESTINATION "${_mcp_cmake_destination}"
    ${_mcp_module_metadata})
endforeach()
if(MCP_ENABLE_HTTP)
  install(TARGETS mcp_http EXPORT mcp_cpp_http_targets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  install(EXPORT mcp_cpp_http_targets FILE mcp_cpp_http_targets.cmake
    NAMESPACE mcp:: DESTINATION "${_mcp_cmake_destination}")
endif()
install(DIRECTORY include/mcp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING PATTERN "*.hpp")

set(MCP_PACKAGE_VENDOR_JSON OFF)
set(MCP_PACKAGE_VENDOR_HTTPLIB OFF)
if(MCP_JSON_VENDOR_HEADER)
  set(MCP_PACKAGE_VENDOR_JSON ON)
  # An explicit header tree may be modular rather than amalgamated.
  # Copy its nlohmann directory so detail/*.hpp remains available as well.
  get_filename_component(_mcp_json_header_directory "${MCP_JSON_VENDOR_HEADER}" DIRECTORY)
  install(DIRECTORY "${_mcp_json_header_directory}"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/mcp_cpp/vendor"
    FILES_MATCHING PATTERN "*.hpp")
endif()
if(MCP_ENABLE_HTTP AND MCP_HTTPLIB_VENDOR_HEADER)
  set(MCP_PACKAGE_VENDOR_HTTPLIB ON)
  install(FILES "${MCP_HTTPLIB_VENDOR_HEADER}"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/mcp_cpp/vendor")
endif()
if(MCP_JSON_VENDOR_LICENSE)
  install(FILES "${MCP_JSON_VENDOR_LICENSE}"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/mcp_cpp/nlohmann")
endif()
if(MCP_ENABLE_HTTP AND MCP_HTTPLIB_VENDOR_LICENSE)
  install(FILES "${MCP_HTTPLIB_VENDOR_LICENSE}"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/mcp_cpp/cpp-httplib")
endif()
install(FILES README.md NOTICE.md
  DESTINATION "${CMAKE_INSTALL_DOCDIR}" OPTIONAL)
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/mcp_cpp")

configure_package_config_file(
  "${PROJECT_SOURCE_DIR}/cmake/mcp_cppConfig.cmake.in"
  "${PROJECT_BINARY_DIR}/mcp_cppConfig.cmake"
  INSTALL_DESTINATION "${_mcp_cmake_destination}"
  PATH_VARS CMAKE_INSTALL_INCLUDEDIR)
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/mcp_cppConfigVersion.cmake"
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES "${PROJECT_BINARY_DIR}/mcp_cppConfig.cmake"
  "${PROJECT_BINARY_DIR}/mcp_cppConfigVersion.cmake"
  DESTINATION "${_mcp_cmake_destination}")

# pcfiledir-relative prefixes allow moving an installation after packaging.
file(RELATIVE_PATH MCP_PC_PREFIX_RELATIVE
  "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
  "${CMAKE_INSTALL_PREFIX}")
set(MCP_PC_JSON_REQUIRES "nlohmann_json = ${MCP_JSON_VERSION}")
set(MCP_PC_VENDOR_CFLAGS "")
if(MCP_PACKAGE_VENDOR_JSON)
  set(MCP_PC_JSON_REQUIRES "")
  string(APPEND MCP_PC_VENDOR_CFLAGS " -I\${includedir}/mcp_cpp/vendor")
endif()
set(MCP_PC_HTTP_REQUIRES "cpp-httplib = ${MCP_HTTPLIB_VERSION}")
set(MCP_PC_HTTP_VENDOR_CFLAGS "")
if(MCP_PACKAGE_VENDOR_HTTPLIB)
  set(MCP_PC_HTTP_REQUIRES "")
  set(MCP_PC_HTTP_VENDOR_CFLAGS " -I\${includedir}/mcp_cpp/vendor")
endif()
set(MCP_PC_THREAD_LIBS "")
set(MCP_PC_HTTP_SYSTEM_LIBS "")
set(MCP_PC_CORE_PRIVATE_SYSTEM_LIBS "")
if(UNIX)
  set(MCP_PC_THREAD_LIBS "-pthread")
endif()
if(WIN32)
  set(MCP_PC_HTTP_SYSTEM_LIBS "-lws2_32")
  set(MCP_PC_CORE_PRIVATE_SYSTEM_LIBS "-lbcrypt")
endif()
set(MCP_PC_CORE_DEFINES "")
set(MCP_PC_STDIO_DEFINES "")
set(MCP_PC_HTTP_DEFINES "")
if(MCP_BUILD_SHARED)
  set(MCP_PC_CORE_DEFINES "-DMCP_CORE_SHARED")
  set(MCP_PC_STDIO_DEFINES "-DMCP_STDIO_SHARED")
  set(MCP_PC_HTTP_DEFINES "-DMCP_HTTP_SHARED")
endif()
if(MCP_ENABLE_HTTP_MTLS)
  string(APPEND MCP_PC_HTTP_REQUIRES " openssl >= 3")
  if(WIN32)
    string(APPEND MCP_PC_HTTP_SYSTEM_LIBS " -lcrypt32")
  endif()
  string(APPEND MCP_PC_HTTP_DEFINES " -DMCP_HTTP_MTLS -DCPPHTTPLIB_OPENSSL_SUPPORT")
endif()
set(MCP_PC_HTTP_WINDOWS_VARIABLE "")
if(WIN32 AND MCP_ENABLE_HTTP)
  set(MCP_PC_HTTP_WINDOWS_VARIABLE "windows_target=${MCP_HTTP_WINDOWS_TARGET}")
  string(APPEND MCP_PC_HTTP_DEFINES " -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=\${windows_target} -DWINVER=\${windows_target}")
endif()
set(MCP_PC_STDIO_MODULES "")
if(MCP_ENABLE_MODULES)
  string(CONCAT MCP_PC_STDIO_MODULES
    "cxx_modules=mcp\n"
    "cxx_module_mcp=\${includedir}/mcp/modules/mcp.cppm")
endif()
foreach(_component core stdio http)
  if(_component STREQUAL "http" AND NOT MCP_ENABLE_HTTP)
    continue()
  endif()
  configure_file("${PROJECT_SOURCE_DIR}/cmake/mcp-${_component}.pc.in"
    "${PROJECT_BINARY_DIR}/mcp-${_component}.pc" @ONLY)
  install(FILES "${PROJECT_BINARY_DIR}/mcp-${_component}.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
endforeach()

if(PROJECT_IS_TOP_LEVEL)
  set(CPACK_PACKAGE_NAME "mcp-cpp-prototypes")
  set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
  set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "C++23 MCP server and typed tools prototypes")
  set(CPACK_GENERATOR "TGZ;ZIP")
  set(CPACK_SOURCE_GENERATOR "TGZ;ZIP")
  # CPack matches absolute paths. Ignore directories inside the source tree only.
  string(REGEX REPLACE [[([][+.*^$()|?\\])]] [[\\\1]] _mcp_source_pattern "${PROJECT_SOURCE_DIR}")
  set(CPACK_VERBATIM_VARIABLES ON)
  set(CPACK_SOURCE_IGNORE_FILES
    "^${_mcp_source_pattern}/(.*/)?(build[^/]*|_stage[^/]*|[.][^/]+|__pycache__)/"
    "/[.]git$" "CMakeUserPresets[.]json$" "[.]zip$" "[.]tar[.]gz$" "[.]pyc$")
  include(CPack)
endif()
message(STATUS "MCP JSON dependency: ${MCP_JSON_PROVIDER}")
if(MCP_ENABLE_HTTP)
  message(STATUS "MCP HTTP dependency: ${MCP_HTTPLIB_PROVIDER}")
endif()
