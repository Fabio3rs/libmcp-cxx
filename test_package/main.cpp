#include <iostream>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <sstream>
#ifdef MCP_CONSUMER_HTTP
#include <httplib.h>
#include <mcp/http.hpp>
#include <memory>
#endif

int main() {
    mcp::Server server{"installed-consumer", "0.1.0"};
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
#ifdef MCP_CONSUMER_HTTP
    auto http_server =
        std::make_shared<mcp::Server>("installed-http-consumer", "0.1.0");
    mcp::HttpTransport transport{
        http_server,
        {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment}};
    httplib::Server http;
    transport.mount(http);
#endif
    std::cout << "Installed MCP consumer linked and ran successfully\n";
}
