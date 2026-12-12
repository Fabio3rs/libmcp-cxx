cmake_minimum_required(VERSION 3.24)
project(mcp_qt_consumer LANGUAGES CXX)

find_package(Qt6 6.4 REQUIRED COMPONENTS Core)
find_package(mcp_cpp 0.1 CONFIG REQUIRED COMPONENTS http)

add_executable(mcp_qt_consumer main.cpp)
target_link_libraries(mcp_qt_consumer PRIVATE mcp::http Qt6::Core)

include(CTest)
if(BUILD_TESTING)
  add_test(NAME qt_consumer COMMAND mcp_qt_consumer)
  set_tests_properties(qt_consumer PROPERTIES TIMEOUT 15)
endif()
