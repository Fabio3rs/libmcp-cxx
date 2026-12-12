#if defined(MCP_CONSUMER_HTTP) && defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN) || !defined(NOMINMAX)
#error "The Windows HTTP package must propagate WIN32_LEAN_AND_MEAN and NOMINMAX"
#endif
#endif

#include <iostream>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <sstream>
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
    std::istringstream input{
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n"};
    std::ostringstream output;
    if (mcp::run_stdio(server, input, output) != 0) {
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
