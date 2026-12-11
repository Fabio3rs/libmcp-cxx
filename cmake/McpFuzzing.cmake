if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "MCP_BUILD_FUZZERS requires Clang with libFuzzer")
endif()

set(_mcp_fuzz_compile -fsanitize=fuzzer-no-link,address,undefined
  -fno-omit-frame-pointer -fno-sanitize-recover=all)
# Keep the instrumented test runtime separate from installed SDK targets.
add_library(mcp_fuzz_runtime STATIC ${_mcp_server_sources} src/stdio.cpp)
target_compile_features(mcp_fuzz_runtime PUBLIC cxx_std_23)
target_include_directories(mcp_fuzz_runtime PUBLIC
  "${PROJECT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(mcp_fuzz_runtime PUBLIC nlohmann_json::nlohmann_json Threads::Threads)
if(WIN32)
  target_link_libraries(mcp_fuzz_runtime PRIVATE bcrypt)
endif()
target_compile_options(mcp_fuzz_runtime PRIVATE ${_mcp_fuzz_compile})

foreach(_fuzzer jsonrpc stdio codec_schema)
  add_executable(mcp_fuzz_${_fuzzer} "tests/fuzz/${_fuzzer}.cpp")
  target_link_libraries(mcp_fuzz_${_fuzzer} PRIVATE mcp_fuzz_runtime)
  target_compile_options(mcp_fuzz_${_fuzzer} PRIVATE ${_mcp_fuzz_compile})
  target_link_options(mcp_fuzz_${_fuzzer} PRIVATE -fsanitize=fuzzer,address,undefined)
  if(MCP_BUILD_TESTS)
    set(_sandbox "${PROJECT_BINARY_DIR}/fuzz/${_fuzzer}")
    file(MAKE_DIRECTORY "${_sandbox}/corpus" "${_sandbox}/artifacts")
    add_test(NAME fuzz_${_fuzzer} COMMAND mcp_fuzz_${_fuzzer}
      -runs=2000 -seed=20251215 -max_len=4096 "-artifact_prefix=${_sandbox}/artifacts/"
      "${_sandbox}/corpus"
      "${PROJECT_SOURCE_DIR}/tests/fuzz/seeds/${_fuzzer}"
      "${PROJECT_SOURCE_DIR}/tests/fuzz/regression/${_fuzzer}")
    set_tests_properties(fuzz_${_fuzzer} PROPERTIES LABELS fuzz TIMEOUT 120)
  endif()
endforeach()
