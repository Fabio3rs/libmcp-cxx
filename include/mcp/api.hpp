#pragma once

// Each component can be static or shared without changing its public headers.
#if defined(_WIN32) && defined(MCP_CORE_SHARED)
#  if defined(MCP_CORE_BUILD)
#    define MCP_CORE_API __declspec(dllexport)
#  else
#    define MCP_CORE_API __declspec(dllimport)
#  endif
#else
#  define MCP_CORE_API
#endif
#if defined(_WIN32) && defined(MCP_STDIO_SHARED)
#  if defined(MCP_STDIO_BUILD)
#    define MCP_STDIO_API __declspec(dllexport)
#  else
#    define MCP_STDIO_API __declspec(dllimport)
#  endif
#else
#  define MCP_STDIO_API
#endif
#if defined(_WIN32) && defined(MCP_HTTP_SHARED)
#  if defined(MCP_HTTP_BUILD)
#    define MCP_HTTP_API __declspec(dllexport)
#  else
#    define MCP_HTTP_API __declspec(dllimport)
#  endif
#else
#  define MCP_HTTP_API
#endif
