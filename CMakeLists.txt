cmake_minimum_required(VERSION 3.24)
project(mcp_cpp VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)

set(_mcp_shared_default OFF)
if(DEFINED BUILD_SHARED_LIBS)
  set(_mcp_shared_default "${BUILD_SHARED_LIBS}")
endif()
option(MCP_BUILD_SHARED "Build the MCP libraries as shared libraries" ${_mcp_shared_default})
option(MCP_ENABLE_MODULES "Build the C++23 module import mcp" OFF)
option(MCP_ENABLE_HTTP_MTLS "Enable optional OpenSSL mutual TLS for HTTP" OFF)
option(MCP_ENABLE_HTTP "Build the cpp-httplib HTTP transport" OFF)
option(MCP_BUILD_EXAMPLES "Build the prototype examples" ${PROJECT_IS_TOP_LEVEL})
option(MCP_BUILD_TESTS "Build the prototype tests" ${PROJECT_IS_TOP_LEVEL})
option(MCP_BUILD_CONFORMANCE_FIXTURE "Build the official MCP runner fixture" OFF)
option(MCP_BUILD_FUZZERS "Build optional native Clang/libFuzzer tests" OFF)
option(MCP_BUILD_METADATA_GENERATOR "Build the optional MCP metadata generator" OFF)
option(MCP_BUILD_BENCHMARKS "Build optional MCP performance benchmarks" OFF)
option(MCP_TEST_PYTHON_SDK "Run interoperability tests with the official Python MCP SDK and Hypothesis" OFF)
option(MCP_INSTALL "Generate installation and package rules" ${PROJECT_IS_TOP_LEVEL})
option(MCP_FETCH_DEPENDENCIES "Allow downloading pinned dependencies if discovery fails" ON)
set(MCP_JSON_SOURCE_DIR "" CACHE PATH "Explicit existing nlohmann/json source or header directory")
set(MCP_HTTPLIB_SOURCE_DIR "" CACHE PATH "Explicit existing cpp-httplib source or header directory")

if(PROJECT_IS_TOP_LEVEL AND NOT DEFINED CMAKE_EXPORT_COMPILE_COMMANDS)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

include(cmake/McpDependencies.cmake)
mcp_resolve_json()
find_package(Threads REQUIRED)
if(MCP_ENABLE_HTTP_MTLS AND NOT MCP_ENABLE_HTTP)
  message(FATAL_ERROR "MCP_ENABLE_HTTP_MTLS requires MCP_ENABLE_HTTP")
endif()
if(MCP_ENABLE_HTTP)
  mcp_resolve_httplib()
endif()

set(_mcp_library_type STATIC)
if(MCP_BUILD_SHARED)
  set(_mcp_library_type SHARED)
endif()

function(mcp_configure_library target component)
  set_target_properties(${target} PROPERTIES
    EXPORT_NAME ${component}
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    POSITION_INDEPENDENT_CODE ON)
  target_compile_features(${target} PUBLIC cxx_std_23)
  target_include_directories(${target} PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  string(TOUPPER "${component}" component_upper)
  target_compile_definitions(${target} PRIVATE "MCP_${component_upper}_BUILD")
  if(MCP_BUILD_SHARED)
    target_compile_definitions(${target} PUBLIC "MCP_${component_upper}_SHARED")
    get_target_property(_library_type ${target} TYPE)
    if(_library_type STREQUAL "SHARED_LIBRARY")
      set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES)
    endif()
    if(NOT DEFINED CMAKE_INSTALL_RPATH)
      if(APPLE)
        set_target_properties(${target} PROPERTIES INSTALL_RPATH "@loader_path")
      elseif(UNIX)
        set_target_properties(${target} PROPERTIES INSTALL_RPATH "$ORIGIN")
      endif()
    endif()
  endif()
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive-)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  add_library(mcp::${component} ALIAS ${target})
endfunction()

set(_mcp_core_sources src/server.cpp src/schema_compatibility.cpp src/tasks.cpp src/client.cpp src/content.cpp src/apps.cpp)
add_library(mcp_core ${_mcp_library_type} ${_mcp_core_sources})
mcp_configure_library(mcp_core core)
target_link_libraries(mcp_core PUBLIC
  "$<BUILD_INTERFACE:nlohmann_json::nlohmann_json>"
  "$<INSTALL_INTERFACE:mcp_cpp_deps::json>"
  Threads::Threads)

if(WIN32)
  target_link_libraries(mcp_core PRIVATE bcrypt)
endif()

add_library(mcp_stdio ${_mcp_library_type} src/stdio.cpp)
mcp_configure_library(mcp_stdio stdio)
target_link_libraries(mcp_stdio PUBLIC mcp_core)

if(MCP_ENABLE_MODULES)
  if(CMAKE_VERSION VERSION_LESS 3.28)
    message(FATAL_ERROR "MCP_ENABLE_MODULES requires CMake 3.28 or newer")
  endif()
  add_library(mcp_module STATIC)
  mcp_configure_library(mcp_module module)
  target_link_libraries(mcp_module PUBLIC mcp_stdio)
  target_sources(mcp_module PUBLIC
    FILE_SET CXX_MODULES BASE_DIRS modules FILES modules/mcp.cppm)
endif()

if(MCP_ENABLE_HTTP)
  add_library(mcp_http ${_mcp_library_type} src/http.cpp src/http_client.cpp src/http_oauth.cpp)
  mcp_configure_library(mcp_http http)
  target_link_libraries(mcp_http PUBLIC mcp_core
    "$<BUILD_INTERFACE:httplib::httplib>"
    "$<INSTALL_INTERFACE:mcp_cpp_deps::httplib>"
    Threads::Threads)
  if(MCP_ENABLE_HTTP_MTLS)
    find_package(OpenSSL 3 REQUIRED COMPONENTS SSL Crypto)
    target_compile_definitions(mcp_http PUBLIC MCP_HTTP_MTLS CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(mcp_http PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    if(WIN32)
      target_link_libraries(mcp_http PUBLIC crypt32)
    endif()
  endif()
  if(WIN32)
    set(MCP_HTTP_WINDOWS_TARGET "0x0A00" CACHE STRING "Minimum Windows API version for the HTTP component")
    if(NOT MCP_HTTP_WINDOWS_TARGET MATCHES "^0[xX][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]$")
      message(FATAL_ERROR "MCP_HTTP_WINDOWS_TARGET must be a four-digit hexadecimal Windows version")
    endif()
    math(EXPR _mcp_http_windows_target "${MCP_HTTP_WINDOWS_TARGET}")
    if(_mcp_http_windows_target LESS 2560)
      message(FATAL_ERROR "MCP HTTP requires MCP_HTTP_WINDOWS_TARGET >= 0x0A00 (Windows 10)")
    endif()
    target_compile_definitions(mcp_http PUBLIC
      WIN32_LEAN_AND_MEAN NOMINMAX
      "_WIN32_WINNT=${MCP_HTTP_WINDOWS_TARGET}" "WINVER=${MCP_HTTP_WINDOWS_TARGET}")
    target_link_libraries(mcp_http PUBLIC ws2_32)
  endif()
endif()

if(MCP_BUILD_CONFORMANCE_FIXTURE)
  if(NOT MCP_ENABLE_HTTP)
    message(FATAL_ERROR "MCP_BUILD_CONFORMANCE_FIXTURE requires MCP_ENABLE_HTTP")
  endif()
  add_executable(mcp_conformance_fixture tests/conformance/fixture.cpp)
  find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
  target_link_libraries(mcp_conformance_fixture PRIVATE mcp::http OpenSSL::Crypto)
endif()

if(MCP_BUILD_EXAMPLES)
  add_executable(mcp_stdio_client_demo examples/stdio_client.cpp)
  target_link_libraries(mcp_stdio_client_demo PRIVATE mcp::stdio)
  add_executable(mcp_minimal_stdio examples/minimal_stdio.cpp)
  target_link_libraries(mcp_minimal_stdio PRIVATE mcp::stdio)
  add_executable(mcp_typed_stdio examples/typed_stdio.cpp)
  target_link_libraries(mcp_typed_stdio PRIVATE mcp::stdio)
  add_executable(mcp_schema_demo examples/schema_demo.cpp)
  target_link_libraries(mcp_schema_demo PRIVATE mcp::core)
  if(MCP_ENABLE_HTTP)
    add_executable(mcp_http_client_demo examples/http_client.cpp)
    target_link_libraries(mcp_http_client_demo PRIVATE mcp::http)
    add_executable(mcp_http_server examples/http_server.cpp)
    target_link_libraries(mcp_http_server PRIVATE mcp::http)
    add_executable(mcp_apps_demo examples/mcp_apps/server.cpp)
    target_link_libraries(mcp_apps_demo PRIVATE mcp::http)
  endif()
endif()

if(MCP_BUILD_BENCHMARKS)
  add_executable(mcp_registry_bench benchmarks/registry.cpp)
  target_link_libraries(mcp_registry_bench PRIVATE mcp::core)
  add_executable(mcp_server_bench benchmarks/server.cpp)
  target_link_libraries(mcp_server_bench PRIVATE mcp::stdio)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT MCP_BUILD_SHARED)
    add_executable(mcp_server_alloc_bench benchmarks/server.cpp benchmarks/allocations.cpp)
    target_link_libraries(mcp_server_alloc_bench PRIVATE mcp::stdio)
    target_compile_definitions(mcp_server_alloc_bench PRIVATE MCP_BENCH_ALLOCATIONS)
  endif()
  if(MCP_ENABLE_HTTP)
    target_link_libraries(mcp_server_bench PRIVATE mcp::http)
    target_compile_definitions(mcp_server_bench PRIVATE MCP_BENCH_HTTP)
  endif()
endif()

if(MCP_BUILD_METADATA_GENERATOR)
  add_executable(mcp_metadata_gen tools/mcp_metadata_gen.cpp)
  target_link_libraries(mcp_metadata_gen PRIVATE mcp::core)
endif()

if(MCP_BUILD_TESTS)
  enable_testing()
  if(MCP_BUILD_METADATA_GENERATOR)
    set(_metadata_header "${CMAKE_CURRENT_BINARY_DIR}/record_metadata.hpp")
    add_custom_command(OUTPUT "${_metadata_header}"
      COMMAND ${CMAKE_COMMAND}
        "-DGENERATOR=$<TARGET_FILE:mcp_metadata_gen>"
        "-DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/tests/metadata/record.json"
        "-DOUTPUT=${_metadata_header}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/metadata/generate.cmake"
      DEPENDS mcp_metadata_gen tests/metadata/record.json tests/metadata/generate.cmake
      VERBATIM)
    add_custom_target(mcp_test_metadata DEPENDS "${_metadata_header}")
    add_executable(mcp_generated_metadata_tests tests/metadata/generated_test.cpp)
    add_dependencies(mcp_generated_metadata_tests mcp_test_metadata)
    target_include_directories(mcp_generated_metadata_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(mcp_generated_metadata_tests PRIVATE mcp::core)
    add_test(NAME generated_metadata COMMAND mcp_generated_metadata_tests)
    add_test(NAME invalid_metadata COMMAND mcp_metadata_gen
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/metadata/duplicate.json")
    set_tests_properties(invalid_metadata PROPERTIES WILL_FAIL TRUE)
    if(MCP_ENABLE_MODULES)
      add_executable(mcp_generated_module_tests tests/metadata/generated_test.cpp)
      add_dependencies(mcp_generated_module_tests mcp_test_metadata)
      target_include_directories(mcp_generated_module_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
      target_compile_definitions(mcp_generated_module_tests PRIVATE MCP_TEST_IMPORT)
      set_property(TARGET mcp_generated_module_tests PROPERTY CXX_SCAN_FOR_MODULES ON)
      target_link_libraries(mcp_generated_module_tests PRIVATE mcp::module)
      add_test(NAME generated_metadata_module COMMAND mcp_generated_module_tests)
    endif()
  endif()
  add_executable(mcp_typing_tests tests/typing_tests.cpp)
  target_link_libraries(mcp_typing_tests PRIVATE mcp::core)
  add_test(NAME typing COMMAND mcp_typing_tests)
  if(MCP_ENABLE_MODULES)
    add_executable(mcp_module_tests tests/module_tests.cpp tests/module_stdio_bridge.cpp)
    set_property(TARGET mcp_module_tests PROPERTY CXX_SCAN_FOR_MODULES ON)
    target_link_libraries(mcp_module_tests PRIVATE mcp::module)
    add_test(NAME module_import COMMAND mcp_module_tests)
  endif()
  add_executable(mcp_protocol_tests tests/protocol_tests.cpp)
  target_link_libraries(mcp_protocol_tests PRIVATE mcp::stdio)
  add_test(NAME protocol COMMAND mcp_protocol_tests)
  if(MCP_ENABLE_HTTP)
    add_executable(mcp_http_session_tests tests/http_session_tests.cpp)
    target_link_libraries(mcp_http_session_tests PRIVATE mcp::http)
    add_test(NAME http_session_idle_timeout COMMAND mcp_http_session_tests)
    set_tests_properties(http_session_idle_timeout PROPERTIES TIMEOUT 15)
    foreach(scenario IN ITEMS
        finite_event_stream incremental_progress server_response_budget
        post_admission subscriptions legacy_resource_subscriptions
        cpp_subscription_client catalog_routing_cache catalog_request_context
        legacy_reverse_input legacy_reverse_input_stream legacy_reconnect_limit)
      add_test(NAME http_${scenario} COMMAND mcp_http_session_tests ${scenario})
      set_tests_properties(http_${scenario} PROPERTIES TIMEOUT 15)
    endforeach()
    if(MCP_ENABLE_HTTP_MTLS)
      find_package(Python3 REQUIRED COMPONENTS Interpreter)
      find_program(MCP_OPENSSL_CLI openssl REQUIRED)
      add_executable(mcp_http_mtls_tests tests/http_mtls_tests.cpp)
      target_link_libraries(mcp_http_mtls_tests PRIVATE mcp::http)
      add_test(NAME http_mtls COMMAND Python3::Interpreter
        "${PROJECT_SOURCE_DIR}/tests/http_mtls.py"
        "${MCP_OPENSSL_CLI}" $<TARGET_FILE:mcp_http_mtls_tests>)
      set_tests_properties(http_mtls PROPERTIES TIMEOUT 30)
    endif()
  endif()

  if(MCP_TEST_PYTHON_SDK)
    if(NOT MCP_BUILD_EXAMPLES)
      message(FATAL_ERROR "MCP_TEST_PYTHON_SDK requires MCP_BUILD_EXAMPLES")
    endif()
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
    add_executable(mcp_sdk_codec_fixture tests/sdk_codec_server.cpp)
    target_link_libraries(mcp_sdk_codec_fixture PRIVATE mcp::stdio)
    add_test(NAME python_codec_stdio COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/python_sdk.py" stdio $<TARGET_FILE:mcp_sdk_codec_fixture> --codec-fixture)
    set_tests_properties(python_codec_stdio PROPERTIES LABELS python_sdk TIMEOUT 1800)
    add_test(NAME python_sdk_stdio COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/python_sdk.py" stdio $<TARGET_FILE:mcp_typed_stdio>)
    add_test(NAME cpp_client_sdk COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/cpp_client_sdk.py"
      $<TARGET_FILE:mcp_stdio_client_demo> $<TARGET_FILE:mcp_typed_stdio>)
    set_tests_properties(cpp_client_sdk PROPERTIES LABELS python_sdk TIMEOUT 60)
    set_tests_properties(python_sdk_stdio PROPERTIES LABELS python_sdk TIMEOUT 1800)
    if(MCP_ENABLE_HTTP)
      target_link_libraries(mcp_sdk_codec_fixture PRIVATE mcp::http)
      target_compile_definitions(mcp_sdk_codec_fixture PRIVATE MCP_CODEC_FIXTURE_HTTP)
      add_test(NAME python_codec_http COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/python_sdk.py" http $<TARGET_FILE:mcp_sdk_codec_fixture> --codec-fixture)
      set_tests_properties(python_codec_http PROPERTIES LABELS python_sdk TIMEOUT 1800)
      add_test(NAME cpp_http_client_sdk COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/cpp_client_sdk.py" --http
        $<TARGET_FILE:mcp_http_client_demo> $<TARGET_FILE:mcp_http_server>)
      set_tests_properties(cpp_http_client_sdk PROPERTIES LABELS python_sdk TIMEOUT 90)
      add_test(NAME python_sdk_http COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/python_sdk.py" http $<TARGET_FILE:mcp_http_server>)
      set_tests_properties(python_sdk_http PROPERTIES LABELS python_sdk TIMEOUT 1800)
      add_test(NAME python_sdk_http_custom_path COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/python_sdk.py" http $<TARGET_FILE:mcp_http_server>
        --http-path /integrations/mcp --profile quick)
      set_tests_properties(python_sdk_http_custom_path PROPERTIES LABELS python_sdk TIMEOUT 1800)
    endif()
  endif()

  if(MCP_BUILD_EXAMPLES)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME minimal_stdio_smoke COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/stdio_smoke.py $<TARGET_FILE:mcp_minimal_stdio> --minimal)
      add_test(NAME stdio_smoke COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/stdio_smoke.py $<TARGET_FILE:mcp_typed_stdio>)
      if(MCP_ENABLE_HTTP)
        add_test(NAME http_smoke COMMAND ${Python3_EXECUTABLE}
          ${PROJECT_SOURCE_DIR}/tests/http_smoke.py $<TARGET_FILE:mcp_http_server>)
        add_test(NAME http_custom_path_smoke COMMAND ${Python3_EXECUTABLE}
          ${PROJECT_SOURCE_DIR}/tests/http_smoke.py $<TARGET_FILE:mcp_http_server> /integrations/mcp)
        set_tests_properties(http_smoke http_custom_path_smoke PROPERTIES TIMEOUT 30)
      endif()
    endif()
  endif()
endif()

if(MCP_BUILD_FUZZERS)
  include(cmake/McpFuzzing.cmake)
endif()

if(MCP_INSTALL)
  include(cmake/McpInstall.cmake)
endif()
