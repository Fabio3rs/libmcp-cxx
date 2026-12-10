#pragma once

// Each component can be static or shared without changing its public headers.
#if defined(_WIN32) && defined(MCP_CORE_SHARED)
#  if defined(MCP_CORE_BUILD)
#    define MCP_CORE_API __declspec(dllexport)
#  else
#    define MCP_CORE_API __declspec(dllimport)
#  endif
#elif defined(MCP_CORE_SHARED) && (defined(__GNUC__) || defined(__clang__))
#  define MCP_CORE_API __attribute__((visibility("default")))
#else
#  define MCP_CORE_API
#endif
#if defined(_WIN32) && defined(MCP_STDIO_SHARED)
#  if defined(MCP_STDIO_BUILD)
#    define MCP_STDIO_API __declspec(dllexport)
#  else
#    define MCP_STDIO_API __declspec(dllimport)
#  endif
#elif defined(MCP_STDIO_SHARED) && (defined(__GNUC__) || defined(__clang__))
#  define MCP_STDIO_API __attribute__((visibility("default")))
#else
#  define MCP_STDIO_API
#endif
#if defined(_WIN32) && defined(MCP_HTTP_SHARED)
#  if defined(MCP_HTTP_BUILD)
#    define MCP_HTTP_API __declspec(dllexport)
#  else
#    define MCP_HTTP_API __declspec(dllimport)
#  endif
#elif defined(MCP_HTTP_SHARED) && (defined(__GNUC__) || defined(__clang__))
#  define MCP_HTTP_API __attribute__((visibility("default")))
#else
#  define MCP_HTTP_API
#endif

// Optional diagnostics for API values that borrow from a parameter or object.
#if defined(__has_cpp_attribute)
#  if __has_cpp_attribute(clang::lifetimebound)
#    define MCP_LIFETIME_BOUND [[clang::lifetimebound]]
#  elif __has_cpp_attribute(msvc::lifetimebound)
#    define MCP_LIFETIME_BOUND [[msvc::lifetimebound]]
#  endif
#endif
#ifndef MCP_LIFETIME_BOUND
#  define MCP_LIFETIME_BOUND
#endif
