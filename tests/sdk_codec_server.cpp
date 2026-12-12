#include <mcp/stdio.hpp>

#if defined(MCP_CODEC_FIXTURE_HTTP)
#include <mcp/http.hpp>
#endif

#include <array>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

enum class Mode { exact, rounded };
using Detail = std::variant<std::uint32_t, std::string>;

struct Values {
    float amplitude;
    std::tuple<Mode, std::vector<std::int16_t>> position;
    std::map<std::string, std::array<std::optional<std::uint16_t>, 2>> channels;
    Detail detail;
    std::unordered_map<std::string, std::pair<std::int16_t, bool>> flags;
    mcp::untagged_variant<std::uint64_t, bool> selector;
};

template <> struct mcp::enum_traits<Mode> {
    inline static constexpr std::array values{
        mcp::enum_entry{Mode::exact, "exact"},
        mcp::enum_entry{Mode::rounded, "rounded"},
    };
};

template <> struct mcp::variant_tags<Detail> {
    inline static constexpr std::array<std::string_view, 2> names{"number",
                                                                  "text"};
};

template <> struct mcp::reflect<Values> {
    inline static const auto fields = std::tuple{
        mcp::field<&Values::amplitude>("amplitude"),
        mcp::field<&Values::position>("position"),
        mcp::field<&Values::channels>("channels"),
        mcp::field<&Values::detail>("detail"),
        mcp::field<&Values::flags>("flags"),
        mcp::field<&Values::selector>("selector"),
    };
};

int main(int argc, char **argv) {
    auto server = std::make_shared<mcp::Server>("codec-fixture", "1");
    server->add_tool<Values>("echo_values", "Round-trip typed values",
                             [](Values value) { return value; });
    server->prompt("review", "Review a source file", mcp::args("file", "focus"),
                   [](std::string file, std::optional<std::string> focus) {
                       return mcp::user_message(file + ": " +
                                                focus.value_or("general"));
                   });
    server->add_raw_prompt(
        {.name = "reference", .title = "Reference"},
        [](const mcp::RequestContext &, const mcp::Json &) {
            return mcp::PromptResult{
                .messages = {mcp::user_message("Read the reference"),
                             {mcp::ContentRole::assistant,
                              mcp::ResourceLink{.uri = "memory://guide",
                                                .name = "guide"}}},
                .description = "Project guide"};
        });
    if (argc == 1) {
        server->add_tool("measure_progress", "", mcp::arguments(),
                         [](const mcp::RequestContext &context) {
                             context.report_progress(0, 2, "starting");
                             context.report_progress(2, 2, "finished");
                             return 42;
                         });
        return mcp::run_stdio(*server);
    }
#if defined(MCP_CODEC_FIXTURE_HTTP)
    if (argc == 2 && std::string_view(argv[1]) == "0") {
        httplib::Server http;
        http.set_tcp_nodelay(true);
        mcp::HttpTransport transport(
            server,
            {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment});
        transport.mount(http);
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            return 1;
        }
        std::cerr << "MCP_HTTP_PORT=" << port << '\n' << std::flush;
        return http.listen_after_bind() ? 0 : 1;
    }
#else
    (void)argv;
#endif
    return 2;
}
