#include "protocol_test_fixtures.hpp"

#include <mcp/client.hpp>
#include <mcp/server.hpp>

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mcp_test {
namespace {

using mcp::Json;

inline constexpr std::string_view cad_instructions = R"md(
# Example CAD

## General rules

- Inspect the document before editing.
- Resolve positioning through "constraints", not C:\manual\offsets.
- Prefer parameters over hardcoded dimensions: `width = 2 * r`.

```json
{"assembly": {"parameters": ["r", "width"]}}
```
)md";

struct CadDefaults {
    void operator()(mcp::ServerMetadata &metadata) const {
        metadata.title = "Example CAD";
        metadata.description = "Parametric CAD editor";
        metadata.instructions = std::string{cad_instructions};
    }
};

// Accepted only as an rvalue: configure must forward it.
struct MoveOnlyTitle {
    std::unique_ptr<std::string> text;
    void operator()(mcp::ServerMetadata &metadata) && {
        metadata.title = std::move(*text);
    }
};

static_assert(mcp::ServerMetadataModifier<mcp::server_args::Title>);
static_assert(mcp::ServerMetadataModifier<mcp::server_args::Icons>);
static_assert(mcp::ServerMetadataModifier<const mcp::server_args::Title &>);
static_assert(mcp::ServerMetadataModifier<CadDefaults>);
static_assert(mcp::ServerMetadataModifier<MoveOnlyTitle>);
static_assert(!mcp::ServerMetadataModifier<MoveOnlyTitle &>);
static_assert(!mcp::ServerMetadataModifier<mcp::ToolRegistration>);
static_assert(!mcp::ServerMetadataModifier<int>);
static_assert(
    std::constructible_from<mcp::server_args::Title, std::string_view>);
static_assert(std::constructible_from<mcp::server_args::Title, std::string>);
static_assert(std::constructible_from<mcp::server_args::Title, const char *>);
static_assert(!std::convertible_to<std::string_view, mcp::server_args::Title>);
static_assert(!std::constructible_from<mcp::server_args::Title, int>);
static_assert(
    !std::constructible_from<mcp::server_args::Title, std::nullptr_t>);
static_assert(std::constructible_from<mcp::Server, std::string, std::string,
                                      mcp::server_args::Title>);
static_assert(std::constructible_from<mcp::Server, std::string, std::string,
                                      mcp::ToolRegistration,
                                      mcp::server_args::Instructions>);
static_assert(std::constructible_from<mcp::Server, std::string, std::string,
                                      mcp::ToolRegistration>);
static_assert(
    !std::constructible_from<mcp::Server, std::string, std::string, int>);

static_assert(mcp::ServerMetadataModifier<mcp::server_args::Metadata>);
static_assert(mcp::ServerMetadataModifier<mcp::server_args::PublishServerInfo>);
static_assert(mcp::ClientMetadataModifier<mcp::client_args::Title>);
static_assert(mcp::ClientMetadataModifier<mcp::client_args::WebsiteUrl>);
static_assert(mcp::ClientMetadataModifier<mcp::client_args::Icons>);
static_assert(!mcp::ClientMetadataModifier<mcp::server_args::Instructions>,
              "clients have no instructions");
static_assert(!mcp::ClientMetadataModifier<mcp::server_args::Metadata>);
static_assert(!mcp::ClientMetadataModifier<MoveOnlyTitle>);

template <class... Args>
concept ClientConfigurable = requires(mcp::Client &client, Args &&...args) {
    client.configure(std::forward<Args>(args)...);
};
static_assert(!ClientConfigurable<>);
static_assert(ClientConfigurable<mcp::client_args::Title>);
static_assert(!ClientConfigurable<mcp::server_args::Instructions>);

template <class... Args>
concept Configurable = requires(mcp::Server &server, Args &&...args) {
    server.configure(std::forward<Args>(args)...);
};
static_assert(!Configurable<>, "configure requires at least one modifier");
static_assert(Configurable<MoveOnlyTitle>);
static_assert(!Configurable<MoveOnlyTitle &>);
static_assert(!Configurable<int>);

Json legacy_initialize(mcp::Server &server, mcp::Session &session) {
    return server
        .dispatch(session, request("initialize",
                                   {{"protocolVersion", "2025-11-25"},
                                    {"capabilities", Json::object()},
                                    {"clientInfo",
                                     {{"name", "test"}, {"version", "1"}}}}))
        ->at("result");
}

Json modern_params(Json params = Json::object()) {
    params["_meta"] = {
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities", Json::object()}};
    return params;
}

Json modern(mcp::Server &server, std::string method,
            Json params = Json::object()) {
    mcp::Session session;
    return server
        .dispatch(session,
                  request(std::move(method), modern_params(std::move(params))))
        ->at("result");
}

template <class Exception, class F> bool throws(F &&operation) {
    try {
        std::forward<F>(operation)();
    } catch (const Exception &) {
        return true;
    }
    return false;
}

} // namespace

void test_server_instructions() {
    using namespace mcp::server_args;
    mcp::Server server{"example-cad", "1.0.0", Title{"Example CAD"},
                       Description{"Parametric CAD editor"},
                       Instructions{cad_instructions}};
    server.add_tool("version", "Returns the application version",
                    mcp::arguments(), [] { return std::string{"1.0.0"}; });
    mcp::Session session;
    const auto legacy = legacy_initialize(server, session);
    check(legacy.at("instructions") == Json(cad_instructions),
          "legacy initialize publishes literal Markdown instructions");
    check(legacy.at("serverInfo") ==
              Json{{"name", "example-cad"},
                   {"version", "1.0.0"},
                   {"title", "Example CAD"},
                   {"description", "Parametric CAD editor"}},
          "legacy serverInfo carries configured presentation fields only");

    const auto discovered = modern(server, "server/discover");
    check(discovered.at("instructions") == Json(cad_instructions) &&
              discovered.at("_meta").at("io.modelcontextprotocol/serverInfo") ==
                  legacy.at("serverInfo"),
          "modern discovery publishes instructions and the same serverInfo");
    const auto called = modern(server, "tools/call", {{"name", "version"}});
    check(!called.contains("instructions") &&
              called.at("_meta").at("io.modelcontextprotocol/serverInfo") ==
                  legacy.at("serverInfo"),
          "instructions are limited to initialize and discovery");
    const auto listed = modern(server, "tools/list");
    check(!listed.contains("instructions"),
          "catalog results do not repeat instructions");

    mcp::Server plain{"plain", "1"};
    mcp::Session plain_session;
    const auto absent = legacy_initialize(plain, plain_session);
    check(!absent.contains("instructions") &&
              absent.at("serverInfo") ==
                  Json{{"name", "plain"}, {"version", "1"}},
          "unconfigured optional fields stay absent in initialize");
    const auto absent_modern = modern(plain, "server/discover");
    check(!absent_modern.contains("instructions") &&
              absent_modern.at("_meta").at(
                  "io.modelcontextprotocol/serverInfo") ==
                  absent.at("serverInfo"),
          "unconfigured optional fields stay absent in discovery");

    mcp::Server empty{"empty", "1", Instructions{""}};
    mcp::Session empty_session;
    check(legacy_initialize(empty, empty_session).at("instructions") == "" &&
              modern(empty, "server/discover").at("instructions") == "",
          "empty instructions remain an explicit value");

    mcp::Server owned{"owned", "1"};
    {
        std::string temporary = "Use parameters.";
        owned.set_instructions(temporary).set_instructions(
            std::string_view{temporary});
        temporary.assign(temporary.size(), 'x');
    }
    check(owned.metadata().instructions == "Use parameters." &&
              modern(owned, "server/discover").at("instructions") ==
                  "Use parameters.",
          "set_instructions copies borrowed text and chains");
}

void test_server_metadata_configuration() {
    using namespace mcp::server_args;
    const mcp::Icon icon{.src = "https://example.test/icon.png",
                         .mime_type = "image/png",
                         .sizes = std::vector<std::string>{"48x48", "any"},
                         .theme = mcp::IconTheme::dark};
    const Title shared_title{"Shared"};
    mcp::Server server{"cad",
                       "2",
                       mcp::ToolRegistration::before_serving,
                       CadDefaults{},
                       shared_title,
                       Title{"Development"},
                       WebsiteUrl{std::string{"https://example.test/cad"}},
                       Icons{{icon}}};
    auto configured = server.metadata();
    check(configured.title == "Development" &&
              configured.description == "Parametric CAD editor" &&
              configured.instructions == cad_instructions && configured.icons &&
              configured.icons->size() == 1,
          "modifiers apply in order and the last repetition wins");
    check(shared_title.value == "Shared",
          "an lvalue modifier is copied, not moved from");

    server.configure(
        MoveOnlyTitle{std::make_unique<std::string>("Moved")},
        [](mcp::ServerMetadata &metadata) { metadata.description.reset(); });
    configured = server.metadata();
    check(configured.title == "Moved" && !configured.description &&
              configured.instructions == cad_instructions,
          "configure composes move-only and custom modifiers on the current "
          "value");

    const auto before = server.metadata().title;
    check(throws<std::runtime_error>([&] {
              server.configure(Title{"Lost"}, [](mcp::ServerMetadata &) {
                  throw std::runtime_error("modifier failure");
              });
          }) &&
              server.metadata().title == before,
          "a throwing modifier preserves the previous configuration");
    check(throws<std::invalid_argument>(
              [&] { server.configure(WebsiteUrl{""}); }) &&
              throws<std::invalid_argument>(
                  [&] { server.configure(Icons{{mcp::Icon{.src = ""}}}); }) &&
              server.metadata().website_url == "https://example.test/cad",
          "invalid final metadata is rejected without partial changes");

    mcp::Session session;
    const auto info = legacy_initialize(server, session).at("serverInfo");
    check(info ==
              Json{{"name", "cad"},
                   {"version", "2"},
                   {"title", "Moved"},
                   {"websiteUrl", "https://example.test/cad"},
                   {"icons",
                    Json::array({Json{{"src", "https://example.test/icon.png"},
                                      {"mimeType", "image/png"},
                                      {"sizes", Json::array({"48x48", "any"})},
                                      {"theme", "dark"}}})}},
          "legacy serverInfo serializes every Implementation field");
    check(throws<std::logic_error>([&] { server.set_instructions("late"); }) &&
              throws<std::logic_error>(
                  [&] { server.configure(Title{"late"}); }) &&
              server.metadata().title == "Moved" &&
              server.metadata().instructions == cad_instructions,
          "metadata is immutable once the server dispatches");

    mcp::Server sealed{"sealed", "1", Icons{}};
    sealed.seal();
    check(throws<std::logic_error>([&] { sealed.set_metadata({}); }),
          "metadata cannot change after seal");
    check(modern(sealed, "server/discover")
                  .at("_meta")
                  .at("io.modelcontextprotocol/serverInfo")
                  .at("icons") == Json::array(),
          "explicit empty icons remain an empty array");

    mcp::Server dynamic{"dynamic", "1", mcp::ToolRegistration::while_serving};
    (void)modern(dynamic, "server/discover");
    check(throws<std::logic_error>([&] { dynamic.set_instructions("late"); }),
          "dynamic tool registration does not make metadata mutable");
}

namespace {

struct Loopback {
    mcp::Server &server;
    mcp::Session session{};
    std::optional<Json> reply{};
    std::vector<std::string> methods{};

    mcp::ClientTransport transport() {
        return {
            [this](const Json &message, std::optional<mcp::ProtocolVersion>) {
                methods.push_back(message.value("method", ""));
                if (auto response = server.dispatch(session, message)) {
                    reply = std::move(*response);
                }
            },
            [this] { return std::exchange(reply, std::nullopt); }};
    }
};

// Replies to each request with a fixed result, or an error for discovery.
struct Scripted {
    std::vector<Json> results;
    std::size_t next = 0;
    std::optional<Json> reply{};

    mcp::ClientTransport transport() {
        return {
            [this](const Json &message, std::optional<mcp::ProtocolVersion>) {
                if (!message.contains("id")) {
                    return;
                }
                auto result = results.at(std::min(next++, results.size() - 1));
                if (result.contains("error")) {
                    reply = mcp::rpc_error(message.at("id"),
                                           result.at("error").get<int>(),
                                           "rejected");
                } else {
                    reply = Json{{"jsonrpc", "2.0"},
                                 {"id", message.at("id")},
                                 {"result", std::move(result)}};
                }
            },
            [this] { return std::exchange(reply, std::nullopt); }};
    }
};

Json legacy_result(Json patch = Json::object()) {
    Json result{{"protocolVersion", "2025-11-25"},
                {"capabilities", {{"tools", Json::object()}}},
                {"serverInfo", {{"name", "peer"}, {"version", "1"}}}};
    result.merge_patch(patch);
    return result;
}

Json discover_result(Json patch = Json::object()) {
    Json result{{"resultType", "complete"},
                {"supportedVersions", {"2026-07-28"}},
                {"capabilities", {{"tools", Json::object()}}},
                {"_meta",
                 {{"io.modelcontextprotocol/serverInfo",
                   {{"name", "peer"}, {"version", "1"}}}}}};
    result.merge_patch(patch);
    return result;
}

} // namespace

void test_client_server_metadata() {
    using namespace mcp::server_args;
    const auto make_server = [] {
        return mcp::Server{"example-cad",
                           "1.0.0",
                           Title{"Example CAD"},
                           WebsiteUrl{"https://example.test/cad"},
                           Icons{{mcp::Icon{.src = "data:image/png;base64,AA==",
                                            .theme = mcp::IconTheme::light}}},
                           Instructions{cad_instructions}};
    };
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        auto server = make_server();
        Loopback loop{server};
        mcp::Client client(loop.transport());
        check(!client.server_info() && !client.instructions(),
              "no server metadata before connecting");
        const auto raw = client.connect(version, "agent", "1");
        const auto info = client.server_info();
        const auto snapshot = info.snapshot();
        const auto icons = info.icons();
        check(client.instructions() == cad_instructions &&
                  info.name() == "example-cad" && info.version() == "1.0.0" &&
                  info.display_name() == "Example CAD" &&
                  info.website_url() == "https://example.test/cad" &&
                  !info.description() && icons && icons->size() == 1 &&
                  icons->front().theme == mcp::IconTheme::light && snapshot &&
                  snapshot->title == "Example CAD" && snapshot->icons &&
                  snapshot->icons->front().src == "data:image/png;base64,AA==",
              "client exposes instructions and serverInfo in both revisions");
        check(raw.at("instructions") == Json(cad_instructions),
              "connection still returns the raw result");
        const auto *text = client.instructions()->data();
        (void)client.list_tools();
        check(client.server_info().raw() == info.raw() &&
                  client.instructions()->data() == text,
              "later requests do not replace the recorded metadata");
    }

    mcp::Server legacy{"legacy", "1", Instructions{"Legacy hints"}};
    Loopback loop{legacy};
    // Force discovery rejection so connect_auto falls back to initialize.
    mcp::Client client(
        {[&](const Json &message, auto) {
             if (message.value("method", "") == "server/discover") {
                 loop.reply = mcp::rpc_error(message.at("id"), -32601,
                                             "Method not found");
             } else if (auto response =
                            legacy.dispatch(loop.session, message)) {
                 loop.reply = std::move(*response);
             }
         },
         [&] { return std::exchange(loop.reply, std::nullopt); }});
    (void)client.connect_auto("agent", "1");
    check(client.instructions() == "Legacy hints" &&
              client.server_info().name() == "legacy",
          "fallback to initialize records legacy metadata");
}

void test_client_metadata_validation() {
    const auto rejects = [](mcp::ProtocolVersion version, Json result) {
        Scripted peer{{std::move(result)}};
        mcp::Client client(peer.transport());
        bool rejected = false;
        try {
            (void)client.connect(version, "agent", "1");
        } catch (const mcp::CallError &) {
            rejected = true;
        }
        return rejected && !client.server_info() && !client.instructions();
    };
    using V = mcp::ProtocolVersion;
    check(
        rejects(V::v2025_11_25, legacy_result({{"instructions", 5}})) &&
            rejects(V::v2025_11_25,
                    [] {
                        auto result = legacy_result();
                        result["instructions"] =
                            nullptr; // merge_patch would erase it
                        return result;
                    }()) &&
            rejects(V::v2025_11_25,
                    legacy_result({{"instructions", Json::array({"a"})}})) &&
            rejects(V::v2025_11_25,
                    legacy_result({{"serverInfo", {{"title", 5}}}})) &&
            rejects(V::v2025_11_25,
                    legacy_result(
                        {{"serverInfo",
                          {{"icons", Json::array({Json{{"src", 1}}})}}}})) &&
            rejects(V::v2025_11_25,
                    legacy_result(
                        {{"serverInfo",
                          {{"icons", Json::array({Json{{"src", "a"},
                                                       {"theme", "x"}}})}}}})),
        "malformed legacy instructions or serverInfo fields are rejected");
    check(rejects(V::v2026_07_28, discover_result({{"instructions", false}})) &&
              rejects(V::v2026_07_28, discover_result({{"_meta", "x"}})) &&
              rejects(V::v2026_07_28,
                      discover_result({{"_meta",
                                        {{"io.modelcontextprotocol/serverInfo",
                                          {{"websiteUrl", 1}}}}}})) &&
              rejects(V::v2026_07_28,
                      discover_result({{"_meta",
                                        {{"io.modelcontextprotocol/serverInfo",
                                          {{"version", 2}}}}}})) &&
              rejects(V::v2026_07_28,
                      [] {
                          auto result = discover_result();
                          result["instructions"] = nullptr;
                          return result;
                      }()),
          "malformed modern instructions or serverInfo metadata are rejected");

    {
        Scripted peer{
            {discover_result({{"_meta", nullptr}, {"instructions", ""}})}};
        mcp::Client client(peer.transport());
        (void)client.connect(V::v2026_07_28, "agent", "1");
        check(
            !client.server_info() && client.instructions() == "",
            "modern serverInfo may be omitted and empty instructions persist");
    }
    {
        Json extra = legacy_result(
            {{"serverInfo", {{"extra", {{"id", 1}}}, {"description", ""}}}});
        Scripted peer{{extra}};
        mcp::Client client(peer.transport());
        (void)client.connect(V::v2025_11_25, "agent", "1");
        check(
            !client.instructions() &&
                client.server_info().copy_json() == extra.at("serverInfo") &&
                client.server_info().description() == "",
            "absent instructions stay absent and unknown fields are preserved");
    }
    {
        // An invalid discovery result leaves no state; a later attempt
        // succeeds.
        Scripted peer{{discover_result({{"instructions", 1}}),
                       discover_result({{"instructions", "second"}})}};
        mcp::Client client(peer.transport());
        check(throws<mcp::CallError>([&] {
                  (void)client.connect(V::v2026_07_28, "agent", "1");
              }) &&
                  !client.instructions(),
              "failed discovery publishes nothing");
        (void)client.connect(V::v2026_07_28, "agent", "1");
        check(client.instructions() == "second" &&
                  client.server_info().name() == "peer",
              "a permitted retry publishes the accepted result");
    }
    {
        // A rejected discovery followed by legacy fallback keeps only legacy
        // data.
        Scripted peer{{Json{{"error", -32601}},
                       legacy_result({{"instructions", "legacy"},
                                      {"serverInfo", {{"name", "old"}}}})}};
        mcp::Client client(peer.transport());
        (void)client.connect_auto("agent", "1");
        check(client.instructions() == "legacy" &&
                  client.server_info().name() == "old",
              "fallback after discovery rejection records legacy metadata");
    }

    Json info{{"name", "srv"},
              {"version", "1"},
              {"icons", Json::array({Json{{"src", "a"}}, Json{{"src", 2}}})}};
    const mcp::ServerInfoView view{&info};
    check(!view.icons() && view.snapshot() && !view.snapshot()->icons &&
              view.display_name() == "srv",
          "views ignore malformed optional fields without inventing values");
    const mcp::ClientInfoView client_view{&info};
    info["icons"] = Json::array();
    check(client_view.icons() && client_view.icons()->empty() &&
              client_view.snapshot()->icons->empty(),
          "client views expose an explicit empty icon array");
}

namespace {

// Records every client message and answers with the given server.
struct Recorder {
    mcp::Server &server;
    mcp::Session session{};
    std::optional<Json> reply{};
    std::vector<Json> sent{};
    bool reject_discovery = false;

    mcp::ClientTransport transport() {
        return {
            [this](const Json &message, std::optional<mcp::ProtocolVersion>) {
                sent.push_back(message);
                if (reject_discovery &&
                    message.value("method", "") == "server/discover") {
                    reply = mcp::rpc_error(message.at("id"), -32601,
                                           "Method not found");
                } else if (auto response = server.dispatch(session, message)) {
                    reply = std::move(*response);
                }
            },
            [this] { return std::exchange(reply, std::nullopt); }};
    }

    // clientInfo as written by the client for the given method.
    Json client_info(std::string_view method) const {
        for (const auto &message : sent) {
            if (message.value("method", "") != method) {
                continue;
            }
            const auto &params = message.at("params");
            return method == "initialize"
                       ? params.at("clientInfo")
                       : params.at("_meta").at(
                             "io.modelcontextprotocol/clientInfo");
        }
        return nullptr;
    }
};

} // namespace

void test_client_info_configuration() {
    using namespace mcp::client_args;
    const Json agent_icon{{"src", "https://example.test/agent.png"},
                          {"mimeType", "image/png"},
                          {"sizes", {"32x32"}},
                          {"theme", "dark"}};
    const Json expected{{"name", "agent"},
                        {"version", "1"},
                        {"title", "Agent"},
                        {"description", "Test agent"},
                        {"websiteUrl", "https://example.test/agent"},
                        {"icons", Json::array({agent_icon})}};
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        std::optional<mcp::ClientInfo> seen;
        mcp::Server server{"server", "1"};
        server.add_tool("who", "Reports the caller", mcp::arguments(),
                        [&](const mcp::RequestContext &ctx) {
                            seen = ctx.client().snapshot();
                            return std::string{"ok"};
                        });
        Recorder peer{server};
        mcp::Client client(peer.transport());
        client.configure(
            Title{"Draft"}, Description{"Test agent"},
            WebsiteUrl{"https://example.test/agent"},
            Icons{{mcp::Icon{.src = "https://example.test/agent.png",
                             .mime_type = "image/png",
                             .sizes = std::vector<std::string>{"32x32"},
                             .theme = mcp::IconTheme::dark}}},
            Title{"Agent"});
        (void)client.connect(version, "agent", "1");
        (void)client.call_dynamic("who", Json::object());
        const auto method = version == mcp::ProtocolVersion::v2025_11_25
                                ? "initialize"
                                : "server/discover";
        check(peer.client_info(method) == expected,
              "the client announces every configured clientInfo field");
        check(seen && seen->title == "Agent" &&
                  seen->description == "Test agent" &&
                  seen->website_url == "https://example.test/agent" &&
                  seen->icons && seen->icons->size() == 1 &&
                  seen->icons->front().theme == mcp::IconTheme::dark,
              "the server exposes the announced clientInfo to handlers");
        if (version == mcp::ProtocolVersion::v2026_07_28) {
            check(peer.client_info("tools/call") == expected,
                  "modern requests repeat the complete clientInfo");
        }
        check(throws<std::logic_error>(
                  [&] { client.configure(Title{"Late"}); }) &&
                  client.metadata().title == "Agent",
              "client metadata is fixed once connected");
    }

    {
        mcp::Server server{"server", "1"};
        Recorder peer{server};
        mcp::Client client(peer.transport());
        (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "agent", "1");
        check(peer.client_info("server/discover") ==
                  Json{{"name", "agent"}, {"version", "1"}},
              "unconfigured clientInfo fields stay absent");
    }
    {
        mcp::Server server{"server", "1"};
        Recorder peer{server, {}, {}, {}, true};
        mcp::Client client(peer.transport());
        client.configure(Title{""}, Icons{});
        (void)client.connect_auto("agent", "1");
        check(peer.client_info("initialize") == Json{{"name", "agent"},
                                                     {"version", "1"},
                                                     {"title", ""},
                                                     {"icons", Json::array()}},
              "fallback initialize keeps explicit empty values");
    }

    mcp::Server server{"server", "1"};
    Recorder peer{server};
    mcp::Client client(peer.transport());
    client.configure(Title{"Kept"});
    check(throws<std::invalid_argument>(
              [&] { client.configure(WebsiteUrl{""}); }) &&
              throws<std::invalid_argument>(
                  [&] { client.configure(Icons{{mcp::Icon{.src = ""}}}); }) &&
              throws<std::runtime_error>([&] {
                  client.configure(Title{"Lost"}, [](mcp::ClientMetadata &) {
                      throw std::runtime_error("modifier failed");
                  });
              }) &&
              client.metadata().title == "Kept" &&
              !client.metadata().website_url && !client.metadata().icons,
          "invalid client metadata or a throwing modifier keeps the old value");
}

void test_server_result_metadata() {
    using namespace mcp::server_args;
    const auto build = Json::object({{"com.example/build", "42"}});
    mcp::Server server{"server", "1", Title{"Server"}, Metadata{build}};
    server.add_tool("version", "", mcp::arguments(),
                    [] { return std::string{"1"}; });
    mcp::Session session;
    const auto legacy = legacy_initialize(server, session);
    check(legacy.at("_meta") == build,
          "legacy initialize publishes the application _meta");
    const auto discovered = modern(server, "server/discover");
    check(discovered.at("_meta").at("com.example/build") == "42" &&
              discovered.at("_meta")
                      .at("io.modelcontextprotocol/serverInfo")
                      .at("title") == "Server",
          "discovery merges the application _meta with serverInfo");
    const auto called = modern(server, "tools/call", {{"name", "version"}});
    check(!called.at("_meta").contains("com.example/build"),
          "application _meta is limited to initialize and discovery");

    mcp::Server invalid{"invalid", "1"};
    for (auto meta : {Json::array(), Json("text"),
                      Json::object({{"io.modelcontextprotocol/serverInfo",
                                     {{"name", "x"}, {"version", "1"}}}}),
                      Json::object({{"progressToken", 1}})}) {
        check(throws<std::invalid_argument>(
                  [&] { invalid.configure(Metadata{meta}); }) &&
                  !invalid.metadata().meta,
              "result _meta must be an object without reserved keys");
    }
    check(throws<std::invalid_argument>([&] {
              invalid.configure(PublishServerInfo{
                  static_cast<mcp::ServerInfoPublication>(9)});
          }),
          "unknown serverInfo publication modes are rejected");

    mcp::Server quiet{
        "quiet", "1", Title{"Quiet"},
        PublishServerInfo{mcp::ServerInfoPublication::discovery_only}};
    quiet.add_tool("version", "", mcp::arguments(),
                   [] { return std::string{"1"}; });
    const auto quiet_discovery = modern(quiet, "server/discover");
    const auto quiet_call = modern(quiet, "tools/call", {{"name", "version"}});
    const auto quiet_list = modern(quiet, "tools/list");
    mcp::Session quiet_session;
    check(quiet_discovery.at("_meta")
                      .at("io.modelcontextprotocol/serverInfo")
                      .at("title") == "Quiet" &&
              !quiet_call.contains("_meta") && !quiet_list.contains("_meta") &&
              legacy_initialize(quiet, quiet_session)
                      .at("serverInfo")
                      .at("title") == "Quiet",
          "discovery_only keeps serverInfo in discovery and initialize only");

    Loopback loop{quiet};
    mcp::Client client(loop.transport());
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "agent", "1");
    (void)client.call_dynamic("version", Json::object());
    check(client.server_info().display_name() == "Quiet",
          "results without serverInfo keep the discovered identity");

    using V = mcp::ProtocolVersion;
    {
        Scripted peer{{legacy_result({{"_meta", "x"}})}};
        mcp::Client strict(peer.transport());
        check(throws<mcp::CallError>([&] {
                  (void)strict.connect(V::v2025_11_25, "agent", "1");
              }) &&
                  !strict.server_info(),
              "a non-object initialize _meta is rejected");
    }
    {
        Scripted peer{{legacy_result({{"_meta", build}})}};
        mcp::Client accepting(peer.transport());
        check(accepting.connect(V::v2025_11_25, "agent", "1").at("_meta") ==
                  build,
              "initialize _meta stays in the raw result");
    }
}

} // namespace mcp_test
