#if defined(MCP_CONSUMER_HTTP) && defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN) || !defined(NOMINMAX)
#error "The Windows HTTP package must propagate WIN32_LEAN_AND_MEAN and NOMINMAX"
#endif
#endif

#include <iostream>
#include <mcp/client.hpp>
#include <mcp/configuration.hpp>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <optional>
#include <sstream>
#include <utility>
#ifdef MCP_CONSUMER_HTTP
#ifdef _WIN32
// Exercise a host that includes the Windows SDK before Winsock 2.
#include <windows.h>
#include <winsock2.h>
static_assert(_WIN32_WINNT >= 0x0A00 && WINVER == _WIN32_WINNT);
#endif
#include <httplib.h>
#include <mcp/http.hpp>
#include <memory>
#endif

int main() {
    mcp::Server server{"installed-consumer", "0.1.0"};
    server.tool("failure", mcp::args(),
                [] { throw mcp::ToolError("error from the consumer"); });
    server.tool("preview", mcp::args("count"), [](int count) {
        return mcp::result(mcp::Structured{count}, mcp::TextContent{"preview"});
    });
    std::istringstream input{
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n"};
    std::ostringstream output;
    auto options = mcp::compose_configuration<mcp::StdioOptions>(
        mcp::stdio_args::MaxMessageBytes{4096});
    mcp::apply_modifiers(options, mcp::stdio_args::MaxResponseBytes{4096});
    if (mcp::run_stdio(server, input, output, std::move(options)) != 0) {
        return 1;
    }
    const auto response = mcp::Json::parse(output.str());
    if (!response.contains("result") || response.at("id") != 1) {
        return 2;
    }
    try {
        (void)mcp::parse_message("{");
        return 3;
    } catch (const mcp::ParseError &) {
    }
    auto session = mcp::Session{mcp::Session::Phase::ready};
    const auto reply =
        server.dispatch(session, {
                                     {"jsonrpc", "2.0"},
                                     {"id", 2},
                                     {"method", "tools/call"},
                                     {"params", {{"name", "failure"}}},
                                 });
    if (!reply || reply->at("result").at("content").at(0).at("text") !=
                      "error from the consumer") {
        return 4;
    }

    mcp::Session connection;
    std::optional<mcp::Json> pending;
    mcp::Client client({
        [&](const mcp::Json &message, auto) {
            pending = server.dispatch(connection, message);
        },
        [&] { return std::exchange(pending, std::nullopt); },
    });
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "installed-consumer", "1");
    const auto preview = client.call_dynamic("preview", {{"count", 2}});
    if (preview.at("structuredContent") != 2 ||
        preview.at("content").at(0).at("text") != "preview") {
        return 5;
    }
    try {
        (void)client.call_dynamic("preview", {{"count", "invalid"}});
        return 6;
    } catch (const mcp::CallError &error) {
        if (error.kind() != mcp::CallError::Kind::tool ||
            error.error_path() != R"($.arguments["count"])") {
            return 7;
        }
    }
#ifdef MCP_CONSUMER_HTTP
    auto http_server =
        std::make_shared<mcp::Server>("installed-http-consumer", "0.1.0");
    mcp::HttpTransport transport(
        http_server,
        {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment});
    httplib::Server http;
    transport.mount(http);
#endif
    std::cout << "Installed MCP consumer linked and ran successfully\n";
}
