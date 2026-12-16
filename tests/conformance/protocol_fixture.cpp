// Captures wire messages produced by the public client and server APIs for the
// independent schema contract check in protocol_contract.py.
//
//   --samples            JSON lines: scenario, revision, direction, type,
//   message
//   --read <revision>    Reads one initialize or discover result from stdin,
//                        connects a Client to it and prints what the public
//                        typed API exposes, re-encoded with wire field names.

#include <mcp/client.hpp>
#include <mcp/server.hpp>

#include <chrono>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using mcp::Json;

struct Sample {
    std::string scenario;
    mcp::ProtocolVersion revision;
    std::string direction;
    std::string type;
    Json message;
};

std::string request_type(std::string_view method) {
    if (method == "initialize") {
        return "InitializeRequest";
    }
    if (method == "notifications/initialized") {
        return "InitializedNotification";
    }
    if (method == "server/discover") {
        return "DiscoverRequest";
    }
    if (method == "tools/call") {
        return "CallToolRequest";
    }
    if (method == "tools/list") {
        return "ListToolsRequest";
    }
    throw std::logic_error("unmapped method in protocol fixture");
}

std::string result_type(std::string_view method) {
    if (method == "initialize") {
        return "InitializeResult";
    }
    if (method == "server/discover") {
        return "DiscoverResult";
    }
    if (method == "tools/call") {
        return "CallToolResult";
    }
    if (method == "tools/list") {
        return "ListToolsResult";
    }
    throw std::logic_error("unmapped result in protocol fixture");
}

// Records both directions of a Client connected to an in-process Server.
void capture(std::vector<Sample> &samples, std::string scenario,
             mcp::ProtocolVersion revision, mcp::Server &server,
             const mcp::ClientMetadata &client_metadata = {}) {
    server.add_tool("echo", "Returns its text",
                    mcp::arguments(mcp::arg<std::string>("text")),
                    [](std::string text) { return text; });
    mcp::Session session;
    std::optional<Json> reply;
    mcp::Client client({
        [&](const Json &message, std::optional<mcp::ProtocolVersion>) {
            const auto method = message.at("method").get<std::string>();
            samples.push_back({scenario, revision, "client_to_server",
                               request_type(method), message});
            if (auto response = server.dispatch(session, message)) {
                if (response->contains("result")) {
                    samples.push_back({scenario, revision, "server_to_client",
                                       result_type(method),
                                       response->at("result")});
                }
                reply = std::move(*response);
            }
        },
        [&] { return std::exchange(reply, std::nullopt); },
    });
    client.set_metadata(client_metadata);
    (void)client.connect(revision, "contract-client", "1.0.0");
    (void)client.list_tools();
    (void)client.call_dynamic("echo", {{"text", "hello"}});
}

void complete_metadata(mcp::Server &server) {
    using namespace mcp::server_args;
    server.configure(
        Title{"Contract Server"}, Description{"Exercises every field"},
        WebsiteUrl{"https://example.test/contract"},
        Icons{{mcp::Icon{.src = "https://example.test/icon.png",
                         .mime_type = "image/png",
                         .sizes = std::vector<std::string>{"48x48"},
                         .theme = mcp::IconTheme::light}}},
        Instructions{"# Contract\n\nUse `echo` for round trips.\n"},
        Metadata{Json::object({{"com.example/build", "contract"}})});
    server.set_cache_hint(mcp::CacheOperation::discover,
                          {std::chrono::minutes(1), mcp::CacheScope::public_});
}

mcp::ClientMetadata complete_client() {
    return {
        .title = "Contract Client",
        .description = "Announces every field",
        .website_url = "https://example.test/client",
        .icons = std::vector{mcp::Icon{.src = "https://example.test/client.svg",
                                       .mime_type = "image/svg+xml",
                                       .sizes = std::vector<std::string>{"any"},
                                       .theme = mcp::IconTheme::dark}},
    };
}

int samples() {
    std::vector<Sample> samples;
    for (const auto revision : {mcp::ProtocolVersion::v2025_11_25,
                                mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server minimal{"contract-server", "1.0.0"};
        capture(samples, "minimal", revision, minimal);
        mcp::Server complete{"contract-server", "1.0.0"};
        complete_metadata(complete);
        capture(samples, "complete", revision, complete, complete_client());
    }
    mcp::Server discovery_only{"contract-server", "1.0.0",
                               mcp::server_args::PublishServerInfo{
                                   mcp::ServerInfoPublication::discovery_only}};
    capture(samples, "discovery_only", mcp::ProtocolVersion::v2026_07_28,
            discovery_only);
    for (const auto &sample : samples) {
        std::cout << Json{{"scenario", sample.scenario},
                          {"revision",
                           mcp::protocol_version_name(sample.revision)},
                          {"direction", sample.direction},
                          {"type", sample.type},
                          {"message", sample.message}}
                         .dump()
                  << '\n';
    }
    return 0;
}

Json encode(const std::optional<std::string> &value) {
    return value ? Json(*value) : Json();
}

// Uses only the typed API so dropped fields show up as missing paths.
Json exposed(const mcp::Client &client) {
    Json result = Json::object();
    if (const auto instructions = client.instructions()) {
        result["instructions"] = *instructions;
    }
    const auto info = client.server_info().snapshot();
    if (!info) {
        return result;
    }
    Json server{{"name", info->name}, {"version", info->version}};
    for (const auto &[key, value] :
         {std::pair{"title", &info->title},
          std::pair{"description", &info->description},
          std::pair{"websiteUrl", &info->website_url}}) {
        if (*value) {
            server[key] = encode(*value);
        }
    }
    if (info->icons) {
        auto icons = Json::array();
        for (const auto &icon : *info->icons) {
            Json item{{"src", icon.src}};
            if (icon.mime_type) {
                item["mimeType"] = *icon.mime_type;
            }
            if (icon.sizes) {
                item["sizes"] = *icon.sizes;
            }
            if (icon.theme) {
                item["theme"] =
                    *icon.theme == mcp::IconTheme::light ? "light" : "dark";
            }
            icons.push_back(std::move(item));
        }
        server["icons"] = std::move(icons);
    }
    result["serverInfo"] = std::move(server);
    return result;
}

int read(std::string_view revision_name) {
    const auto revision = mcp::parse_protocol_version(revision_name);
    if (!revision) {
        throw std::invalid_argument("unknown revision");
    }
    const std::string text{std::istreambuf_iterator<char>(std::cin),
                           std::istreambuf_iterator<char>()};
    const auto input = Json::parse(text);
    std::optional<Json> reply;
    mcp::Client client({
        [&](const Json &message, std::optional<mcp::ProtocolVersion>) {
            if (message.contains("id")) {
                reply = Json{{"jsonrpc", "2.0"},
                             {"id", message.at("id")},
                             {"result", input}};
            }
        },
        [&] { return std::exchange(reply, std::nullopt); },
    });
    (void)client.connect(*revision, "contract-client", "1.0.0");
    std::cout << exposed(client).dump() << '\n';
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    try {
        const std::vector<std::string_view> args(argv + 1, argv + argc);
        if (args.size() == 1 && args[0] == "--samples") {
            return samples();
        }
        if (args.size() == 2 && args[0] == "--read") {
            return read(args[1]);
        }
        std::cerr << "usage: mcp_protocol_contract_fixture --samples | --read "
                     "<revision>\n";
        return 2;
    } catch (const std::exception &error) {
        std::cerr << "protocol fixture failed: " << error.what() << '\n';
        return 1;
    }
}
