#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <mcp/server.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace demo {
struct Percent {
    unsigned value{};
};
struct SearchArgs {
    std::string query;
    mcp::presence<std::uint16_t> limit;
    bool case_sensitive = false;
};
struct SearchResult {
    std::vector<std::string> matches;
    std::uint32_t count{};
    std::string internal_note = "This member is never published";
};
} // namespace demo

template <> struct mcp::codec<demo::Percent> {
    static mcp::Json schema() {
        return {{"type", "integer"}, {"minimum", 0}, {"maximum", 100}};
    }
    static demo::Percent decode(const mcp::Json &json,
                                const std::string &path) {
        const auto value = mcp::decode<unsigned>(json, path);
        if (value > 100) {
            throw mcp::ValidationError(path +
                                       ": expected percentage from 0 to 100");
        }
        return {value};
    }
    static mcp::Json encode(const demo::Percent &percent) {
        return decode(mcp::Json(percent.value), "$.result").value;
    }
};

template <> struct mcp::reflect<demo::SearchArgs> {
    inline static const auto fields = std::tuple{
        mcp::field<&demo::SearchArgs::query>(
            "query", "Text to search in the example catalog")
            .alias("q")
            .input_only(),
        mcp::field<&demo::SearchArgs::limit>(
            "limit", "Maximum matches; omitted or null means no limit")
            .alias("max_results"),
        mcp::field<&demo::SearchArgs::case_sensitive>(
            "case_sensitive", "Use ASCII case-sensitive matching")
            .default_value(false)};
};
template <> struct mcp::reflect<demo::SearchResult> {
    inline static const auto fields = std::tuple{
        mcp::field<&demo::SearchResult::matches>("matches", "Matching names"),
        mcp::field<&demo::SearchResult::count>("count",
                                               "Number of returned matches")
            .output_only()};
};

namespace demo {
inline SearchResult search(const SearchArgs &args) {
    static const std::vector<std::string> catalog{"CMake",        "Conan",
                                                  "cpp-httplib",  "cxx_execute",
                                                  "GambiarraORM", "pkg-config"};
    auto normalize = [&](std::string text) {
        if (!args.case_sensitive) {
            std::transform(text.begin(), text.end(), text.begin(),
                           [](unsigned char c) {
                               return c >= 'A' && c <= 'Z'
                                          ? static_cast<char>(c + ('a' - 'A'))
                                          : static_cast<char>(c);
                           });
        }
        return text;
    };
    const auto needle = normalize(args.query);
    SearchResult result;
    for (const auto &item : catalog) {
        if (args.limit.has_value() &&
            result.matches.size() >= args.limit.value()) {
            break;
        }
        if (normalize(item).find(needle) != std::string::npos) {
            result.matches.push_back(item);
        }
    }
    result.count = static_cast<std::uint32_t>(result.matches.size());
    return result;
}

struct CountCalls {
    using Input = void;
    using Output = std::uint64_t;
    using Error = void;

    static constexpr auto name = "count_calls";
    static constexpr auto description =
        "Demonstrate an owned move-only callback";

    Output operator()() {
        if (*counter == std::numeric_limits<Output>::max()) {
            throw mcp::ToolError("Counter exhausted");
        }
        return ++*counter;
    }

  private:
    std::unique_ptr<Output> counter = std::make_unique<Output>(0);
};

// Guidance that MCP clients may add to the model context. The tools still
// validate their own inputs.
inline constexpr std::string_view instructions = R"md(
# Typed tools

- `sum` adds two 32-bit integers.
- `search` returns matches for a nonempty query.
)md";

inline void register_tools(mcp::Server &server) {
    // Prototype 1: argument names are explicit; types/schema/decoder are
    // shared.
    server.add_tool(
        mcp::make_tool("sum", mcp::args("a", "b"),
                       [](std::int32_t a, std::int32_t b) -> std::int64_t {
                           return static_cast<std::int64_t>(a) + b;
                       })
            .description(
                "Add two signed 32-bit integers without overflowing the result")
            .title("Sum")
            .annotations({.open_world = false})
            .read_only());

    // Prototype 2: ordinary C++ structs, explicit fields, generated
    // input/output.
    server.add_tool<SearchArgs>(
        "search", "Search the small in-memory package catalog", search);

    // Prototype 3: a custom semantic type with a shared range contract.
    server.add_tool("validate_percent", "Validate and return a percentage",
                    mcp::arguments(mcp::arg<Percent>("value")),
                    [](Percent value) { return value; });

    // Prototype 4: escape hatch for a schema/decoder managed by the
    // application.
    server.add_raw_tool(
        "echo", "Echo one string (manual schema and validation)",
        {{"type", "object"},
         {"properties", {{"message", {{"type", "string"}}}}},
         {"required", mcp::Json::array({"message"})},
         {"additionalProperties", false}},
        [](const mcp::Json &args) {
            if (args.size() != 1 || !args.contains("message") ||
                !args["message"].is_string()) {
                throw mcp::ValidationError("$.arguments: exactly one string "
                                           "field 'message' is required");
            }
            return mcp::ToolResult::text(args["message"].get<std::string>());
        });

    // Counter is server-wide, across sessions.
    server.add_tool(CountCalls{});
}
} // namespace demo
