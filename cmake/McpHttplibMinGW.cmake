# GCC's emutls_destroy can release the storage before MinGW runs C++
# thread_local destructors. Only transform the pinned standalone header.
function(mcp_httplib_mingw_header input output)
  file(READ "${input}" _source)
  string(REPLACE "#include <array>" "#include <array>\n#include <string_view>"
         _source "${_source}")

  # Keep upstream as the single source of the accepted and prohibited names.
  foreach(_name IN ITEMS methods prohibited_trailers)
    string(REGEX MATCH "thread_local [^;{]+ ${_name}[^;{]*[{][^}]+[}];" _table "${_source}")
    string(REGEX MATCHALL "[\"][A-Za-z-]+[\"]" _names "${_table}")
    list(SORT _names)
    list(LENGTH _names _count)
    list(JOIN _names ",\n      " _values)
    string(REPLACE "${_table}"
           "static constexpr std::array<std::string_view, ${_count}> ${_name}{\n      ${_values}};"
           _source "${_source}")
  endforeach()

  string(REPLACE "const std::set<std::string> &builtin_methods()"
                 "bool is_builtin_method(std::string_view method)" _source "${_source}")
  string(REPLACE "const std::set<std::string> &Server::builtin_methods()"
                 "bool Server::is_builtin_method(std::string_view method)" _source "${_source}")
  string(REPLACE "return methods;"
                 "return std::binary_search(methods.begin(), methods.end(), method);"
                 _source "${_source}")
  string(REPLACE "builtin_methods().count(method)" "is_builtin_method(method)"
                 _source "${_source}")
  string(REPLACE [=[  const auto &methods = builtin_methods();

  if (methods.find(req.method) == methods.end() &&]=]
                 "  if (!is_builtin_method(req.method) &&" _source "${_source}")

  # Trailer names are case-insensitive. Use httplib's byte folding in both
  # comparison directions without allocating a lowercase copy of the key.
  string(REPLACE "if (prohibited_trailers.find(key) == prohibited_trailers.end()) {"
    [=[const auto less = [](std::string_view a, std::string_view b) {
              return std::lexicographical_compare(
                  a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
                    return case_ignore::to_lower(x) < case_ignore::to_lower(y);
                  });
            };
            if (!std::binary_search(prohibited_trailers.begin(),
                                    prohibited_trailers.end(), key, less)) {]=]
    _source "${_source}")

  file(CONFIGURE OUTPUT "${output}" CONTENT "${_source}" @ONLY NEWLINE_STYLE UNIX)
  file(SHA256 "${output}" _patched_sha256)
  if(NOT _patched_sha256 STREQUAL "5fdd0a3d38e88021d8b7520aefba650573e9cf257c069052fad109d5b30237f4")
    message(FATAL_ERROR "Review the MinGW cpp-httplib lookup table workaround")
  endif()
endfunction()
