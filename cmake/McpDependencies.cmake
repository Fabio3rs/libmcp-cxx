include_guard(DIRECTORY)

# Installed dependency versions and verified upstream download inputs.
set(MCP_JSON_VERSION 3.12.0)
set(MCP_JSON_COMMIT 55f93686c01528224f448c19128836e7df245f72)
set(MCP_HTTPLIB_VERSION 0.20.1)
set(MCP_HTTPLIB_COMMIT 3af7f2c16147f3fbc6e4d717032daf505dc1652c)

# Existing targets win, including targets provided by an enclosing project.
# The explicit source directory is useful for a Git submodule. No recursive
# filesystem search, package installation, or network access is implicit.
function(mcp_resolve_json)
  if(TARGET nlohmann_json::nlohmann_json)
    set(MCP_JSON_PROVIDER "existing target" PARENT_SCOPE)
    return()
  endif()

  if(MCP_JSON_SOURCE_DIR)
    if(EXISTS "${MCP_JSON_SOURCE_DIR}/CMakeLists.txt")
      add_subdirectory("${MCP_JSON_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/mcp-deps/json" EXCLUDE_FROM_ALL)
    else()
      mcp_json_header_target("${MCP_JSON_SOURCE_DIR}" _mcp_json_header)
      set(MCP_JSON_VENDOR_HEADER "${_mcp_json_header}" PARENT_SCOPE)
    endif()
    if(NOT TARGET nlohmann_json::nlohmann_json)
      message(FATAL_ERROR "MCP_JSON_SOURCE_DIR did not provide nlohmann_json::nlohmann_json")
    endif()
    set(MCP_JSON_PROVIDER "explicit directory" PARENT_SCOPE)
    return()
  endif()

  find_package(nlohmann_json ${MCP_JSON_VERSION} EXACT CONFIG QUIET)
  if(TARGET nlohmann_json::nlohmann_json)
    set(MCP_JSON_PROVIDER "find_package" PARENT_SCOPE)
    return()
  endif()

  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(MCP_SYSTEM_JSON QUIET IMPORTED_TARGET nlohmann_json=${MCP_JSON_VERSION})
    if(TARGET PkgConfig::MCP_SYSTEM_JSON)
      add_library(nlohmann_json::nlohmann_json ALIAS PkgConfig::MCP_SYSTEM_JSON)
      set(MCP_JSON_PROVIDER "pkg-config" PARENT_SCOPE)
      return()
    endif()
  endif()

  if(MCP_FETCH_DEPENDENCIES)
    include(FetchContent)
    FetchContent_Declare(mcp_json
      URL https://raw.githubusercontent.com/nlohmann/json/${MCP_JSON_COMMIT}/single_include/nlohmann/json.hpp
      URL_HASH SHA256=aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63
      DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(mcp_json)
    if(MCP_INSTALL)
      FetchContent_Declare(mcp_json_license
        URL https://raw.githubusercontent.com/nlohmann/json/${MCP_JSON_COMMIT}/LICENSE.MIT
        URL_HASH SHA256=46a65cffd1ea955132d95a8dd921640714a8d6b537d2e4e482d31145ae95b603
        DOWNLOAD_NO_EXTRACT TRUE)
      FetchContent_MakeAvailable(mcp_json_license)
      set(MCP_JSON_VENDOR_LICENSE "${mcp_json_license_SOURCE_DIR}/LICENSE.MIT" PARENT_SCOPE)
    endif()
    configure_file("${mcp_json_SOURCE_DIR}/json.hpp"
      "${mcp_json_BINARY_DIR}/nlohmann/json.hpp" COPYONLY)
    mcp_json_header_target("${mcp_json_BINARY_DIR}" _mcp_json_header)
    set(MCP_JSON_VENDOR_HEADER "${_mcp_json_header}" PARENT_SCOPE)
    set(MCP_JSON_PROVIDER "SHA-256 verified FetchContent" PARENT_SCOPE)
    return()
  endif()
  message(FATAL_ERROR "nlohmann/json was not found. Supply nlohmann_json::nlohmann_json, set MCP_JSON_SOURCE_DIR or CMAKE_PREFIX_PATH, or enable MCP_FETCH_DEPENDENCIES.")
endfunction()

function(mcp_json_header_target directory output_header)
  set(_header "")
  foreach(_suffix include/nlohmann/json.hpp single_include/nlohmann/json.hpp nlohmann/json.hpp)
    if(EXISTS "${directory}/${_suffix}")
      set(_header "${directory}/${_suffix}")
      break()
    endif()
  endforeach()
  if(NOT _header)
    message(FATAL_ERROR "No nlohmann/json.hpp header found in ${directory}")
  endif()
  get_filename_component(_nlohmann_dir "${_header}" DIRECTORY)
  get_filename_component(_include_dir "${_nlohmann_dir}" DIRECTORY)
  add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED GLOBAL)
  set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_include_dir}")
  set(${output_header} "${_header}" PARENT_SCOPE)
endfunction()

function(mcp_resolve_httplib)
  if(TARGET httplib::httplib)
    set(MCP_HTTPLIB_PROVIDER "existing target" PARENT_SCOPE)
    return()
  endif()

  if(MCP_HTTPLIB_SOURCE_DIR)
    if(EXISTS "${MCP_HTTPLIB_SOURCE_DIR}/CMakeLists.txt")
      add_subdirectory("${MCP_HTTPLIB_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/mcp-deps/httplib" EXCLUDE_FROM_ALL)
    else()
      mcp_httplib_header_target("${MCP_HTTPLIB_SOURCE_DIR}" _mcp_http_header)
      set(MCP_HTTPLIB_VENDOR_HEADER "${_mcp_http_header}" PARENT_SCOPE)
    endif()
    if(NOT TARGET httplib::httplib)
      message(FATAL_ERROR "MCP_HTTPLIB_SOURCE_DIR did not provide httplib::httplib")
    endif()
    set(MCP_HTTPLIB_PROVIDER "explicit directory" PARENT_SCOPE)
    return()
  endif()

  find_package(httplib ${MCP_HTTPLIB_VERSION} EXACT CONFIG QUIET)
  if(TARGET httplib::httplib)
    set(MCP_HTTPLIB_PROVIDER "find_package" PARENT_SCOPE)
    return()
  endif()

  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(MCP_SYSTEM_HTTPLIB QUIET IMPORTED_TARGET GLOBAL cpp-httplib=${MCP_HTTPLIB_VERSION})
    if(TARGET PkgConfig::MCP_SYSTEM_HTTPLIB)
      add_library(httplib::httplib ALIAS PkgConfig::MCP_SYSTEM_HTTPLIB)
      set(MCP_HTTPLIB_PROVIDER "pkg-config" PARENT_SCOPE)
      return()
    endif()
  endif()

  if(MCP_FETCH_DEPENDENCIES)
    include(FetchContent)
    FetchContent_Declare(mcp_httplib
      URL https://raw.githubusercontent.com/yhirose/cpp-httplib/${MCP_HTTPLIB_COMMIT}/httplib.h
      URL_HASH SHA256=7d3f813d05dad23b9c66eb6d9c1ff3d66f6acfaf6e5900ce960f7990e78079ea
      DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(mcp_httplib)
    if(MCP_INSTALL)
      FetchContent_Declare(mcp_httplib_license
        URL https://raw.githubusercontent.com/yhirose/cpp-httplib/${MCP_HTTPLIB_COMMIT}/LICENSE
        URL_HASH SHA256=4b45cbe16d7b71b89ae6127e26e0d90a029198ca5e958ad8e3d0b8bbed364d8b
        DOWNLOAD_NO_EXTRACT TRUE)
      FetchContent_MakeAvailable(mcp_httplib_license)
      set(MCP_HTTPLIB_VENDOR_LICENSE "${mcp_httplib_license_SOURCE_DIR}/LICENSE" PARENT_SCOPE)
    endif()
    mcp_httplib_header_target("${mcp_httplib_SOURCE_DIR}" _mcp_http_header)
    set(MCP_HTTPLIB_VENDOR_HEADER "${_mcp_http_header}" PARENT_SCOPE)
    set(MCP_HTTPLIB_PROVIDER "SHA-256 verified FetchContent" PARENT_SCOPE)
    return()
  endif()
  message(FATAL_ERROR "cpp-httplib was not found. Supply httplib::httplib, set MCP_HTTPLIB_SOURCE_DIR or CMAKE_PREFIX_PATH, or enable MCP_FETCH_DEPENDENCIES.")
endfunction()

function(mcp_httplib_header_target directory output_header)
  set(_header "")
  foreach(_suffix httplib.h include/httplib.h)
    if(EXISTS "${directory}/${_suffix}")
      set(_header "${directory}/${_suffix}")
      break()
    endif()
  endforeach()
  if(NOT _header)
    message(FATAL_ERROR "No httplib.h header found in ${directory}")
  endif()
  get_filename_component(_include_dir "${_header}" DIRECTORY)
  add_library(httplib::httplib INTERFACE IMPORTED GLOBAL)
  set_target_properties(httplib::httplib PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_include_dir}")
  set(${output_header} "${_header}" PARENT_SCOPE)
endfunction()
