#include <mcp/http.hpp>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

const mcp::ImageContent pixel{"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAA"
                              "C0lEQVR42mP8/x8AAwMCAO+jHuoAAAAASUVORK5CYII=",
                              "image/png"};
const mcp::AudioContent sample{
    "UklGRiYAAABXQVZFZm10IBAAAAABAAEAQB8AAEAfAAABAAgAZGF0YQIAAACAgA==",
    "audio/wav"};

mcp::EmbeddedResource embedded(std::string uri) {
    return {mcp::TextResourceContents{std::move(uri), "Fixture resource",
                                      "text/plain"}};
}

void register_fixture(mcp::Server &server) {
    server.tool("test_simple_text", mcp::args(),
                [] { return mcp::ToolResult::text("Fixture text"); });
    server.tool("test_image_content", mcp::args(),
                [] { return mcp::ToolResult::from_content({pixel}); });
    server.tool("test_audio_content", mcp::args(),
                [] { return mcp::ToolResult::from_content({sample}); });
    server.tool("test_embedded_resource", mcp::args(), [] {
        return mcp::ToolResult::from_content(
            {embedded("test://embedded-resource")});
    });
    server.tool("test_multiple_content_types", mcp::args(), [] {
        return mcp::ToolResult::from_content(
            {mcp::TextContent{"Mixed content"}, pixel,
             embedded("test://mixed-content-resource")});
    });
    server.tool("test_error_handling", mcp::args(),
                [] { return mcp::ToolResult::error("Fixture error"); });
    server.add_resource(
        {.uri = "test://static-text",
         .name = "Text",
         .mime_type = "text/plain"},
        [](const mcp::RequestContext &) {
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                "test://static-text", "Fixture text", "text/plain"}};
        });
    server.add_resource(
        {.uri = "test://static-binary",
         .name = "Image",
         .mime_type = "image/png"},
        [](const mcp::RequestContext &) {
            return std::vector<mcp::ResourceContents>{mcp::BlobResourceContents{
                "test://static-binary", pixel.data, pixel.mime_type}};
        });
    server.add_resource_template(
        {.uri_template = "test://template/{id}/data",
         .name = "Data",
         .mime_type = "application/json"},
        [](const mcp::RequestContext &, std::string_view uri,
           const mcp::Json &arguments) {
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                std::string(uri), arguments.dump(), "application/json"}};
        });
    server.prompt("test_simple_prompt", "Text prompt", mcp::args(), [] {
        return mcp::PromptResult{{mcp::user_message("Fixture prompt")}};
    });
    server.prompt(
        "test_prompt_with_arguments", "Parameterized prompt",
        mcp::args("arg1", "arg2"), [](std::string first, std::string second) {
            return mcp::PromptResult{{mcp::user_message(first + " " + second)}};
        });
    server.add_completion(
        mcp::PromptReference{"test_prompt_with_arguments"}, "arg1",
        [](const mcp::RequestContext &, std::string_view prefix,
           const mcp::CompletionArguments &) {
            mcp::CompletionResult result;
            for (std::string_view value :
                 {"paris", "park", "party", "testing"}) {
                if (value.starts_with(prefix)) {
                    result.values.emplace_back(value);
                }
            }
            return result;
        });
    server.prompt("test_prompt_with_embedded_resource", "Resource prompt",
                  mcp::args("resourceUri"), [](std::string uri) {
                      return mcp::PromptResult{
                          {{mcp::ContentRole::user, embedded(std::move(uri))},
                           mcp::user_message("Read the resource")}};
                  });
    server.prompt("test_prompt_with_image", "Image prompt", mcp::args(), [] {
        return mcp::PromptResult{{{mcp::ContentRole::user, pixel},
                                  mcp::user_message("Read the image")}};
    });
}

int serve() {
    auto server = std::make_shared<mcp::Server>("libmcp-cxx-conformance", "1");
    server->set_catalog_page_size(2);
    register_fixture(*server);
    httplib::Server http;
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind conformance listener");
    }
    const auto suffix = ":" + std::to_string(port);
    mcp::HttpTransport transport(
        server, {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
                 .allowed_origins = {"http://127.0.0.1" + suffix,
                                     "http://localhost" + suffix}});
    transport.mount(http);
    std::cout << "http://127.0.0.1:" << port << "/mcp" << std::endl;
    return http.listen_after_bind() ? 0 : 1;
}

std::string_view environment(const char *name) {
    if (const auto *value = std::getenv(name)) {
        return value;
    }
    return {};
}

void run_client(std::string_view url) {
    using namespace std::chrono_literals;
    if (!url.starts_with("http://")) {
        throw std::invalid_argument("Expected HTTP fixture URL");
    }
    const auto path = url.find('/', 7);
    httplib::Client http(std::string(url.substr(0, path)));
    http.set_connection_timeout(3s);
    http.set_read_timeout(3s);
    const auto revision = mcp::parse_protocol_version(
        environment("MCP_CONFORMANCE_PROTOCOL_VERSION"));
    if (!revision) {
        throw std::invalid_argument(
            "Conformance runner did not specify an MCP revision");
    }
    mcp::HttpClientTransport transport(
        http, {.path = path == std::string_view::npos
                           ? "/"
                           : std::string(url.substr(path))});
    mcp::Client client(transport.transport());
    (void)client.connect(*revision, "libmcp-cxx-conformance", "1");
    const auto scenario = environment("MCP_CONFORMANCE_SCENARIO");
    if (scenario == "tools_call") {
        (void)client.call_dynamic("add_numbers", {{"a", 1}, {"b", 2}});
    } else if (scenario == "http-custom-headers") {
        const auto context =
            mcp::Json::parse(environment("MCP_CONFORMANCE_CONTEXT"));
        for (const auto &call : context.at("toolCalls")) {
            (void)client.call_dynamic(call.at("name").get<std::string>(),
                                      call.at("arguments"));
        }
    } else if (scenario == "http-standard-headers") {
        (void)client.list_tools();
        (void)client.call_dynamic("test_headers");
        (void)client.list_resources();
        (void)client.read_resource("file:///path/to/file%20name.txt");
        (void)client.list_prompts();
        (void)client.get_prompt("test_prompt");
    } else if (scenario == "http-invalid-tool-headers") {
        const auto catalog = client.list_tools();
        if (catalog.tools.size() != 1 ||
            catalog.tools.front().name != "valid_tool") {
            throw std::runtime_error(
                "Client exposed unexpected tool descriptions");
        }
        (void)client.call_dynamic("valid_tool", {{"region", "us-west1"}});
    } else if (scenario == "request-metadata" ||
               scenario == "json-schema-ref-no-deref" ||
               scenario == "json-schema-2020-12-preservation") {
        (void)client.list_tools();
    } else if (scenario == "elicitation-sep1034-client-defaults") {
        (void)client.call_dynamic("test_client_elicitation_defaults");
    } else if (scenario == "sep-2322-client-request-state") {
        (void)client.call_dynamic("test_mrtr_echo_state");
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "server") {
            return serve();
        }
        if (argc == 3 && std::string_view(argv[1]) == "client") {
            run_client(argv[2]);
            return 0;
        }
        throw std::invalid_argument(
            "Usage: mcp_conformance_fixture server | client URL");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
