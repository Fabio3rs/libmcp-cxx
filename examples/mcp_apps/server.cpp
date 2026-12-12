#include <mcp/apps.hpp>
#include <mcp/http.hpp>

#include <httplib.h>

#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "Usage: mcp_apps_demo path/to/panel.html\n";
        return 2;
    }
    std::ifstream asset(argv[1], std::ios::binary);
    if (!asset) {
        std::cerr << "Could not open the MCP App HTML asset\n";
        return 1;
    }
    std::string html(std::istreambuf_iterator<char>{asset}, {});
    const std::string uri = "ui://example/temperature";
    auto server = std::make_shared<mcp::Server>("temperature-app", "1");
    server->register_extension(std::string(mcp::apps::extension_id));
    mcp::apps::add_resource(
        *server, {.uri = uri, .name = "Temperature panel"}, std::move(html),
        {.csp = mcp::apps::ResourceCsp{}, .prefers_border = true});
    server->add_tool(
        mcp::make_tool("convert_temperature", mcp::args("celsius"),
                       [](double celsius) {
                           const double fahrenheit = celsius * 1.8 + 32;
                           return mcp::multimodal_result(fahrenheit)
                               .text(std::to_string(fahrenheit) + " °F")
                               .block(mcp::ImageContent{
                                   "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAA"
                                   "C0lEQVR42mP8/x8AAwMCAO+jHuoAAAAASUVORK5CYII=",
                                   "image/png"});
                       }),
        mcp::tool_args::Description{"Convert Celsius to Fahrenheit"},
        mcp::tool_args::ReadOnly{}, mcp::apps::ToolUi{.resource_uri = uri});

    httplib::Server http;
    const int port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        std::cerr << "Could not bind a loopback port\n";
        return 1;
    }
    const auto authority = "127.0.0.1:" + std::to_string(port);
    mcp::HttpTransport transport(
        server, {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
                 .allowed_hosts = {authority}});
    transport.mount(http, "/mcp");
    std::cout << "http://" << authority << "/mcp" << std::endl;
    return http.listen_after_bind() ? 0 : 1;
}
