#include <mcp/apps.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>
#include <mcp/tasks.hpp>

#ifdef MCP_REPRESENTATIVE_HTTP
#include <mcp/http.hpp>
#include <atomic>
#include <chrono>
#include <thread>
#endif

#include <array>
#include <deque>
#if __has_include(<expected>)
#include <expected>
#endif
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>
#include <stdexcept>
#include <string_view>
#include <utility>

struct Viewport {
    int revision;
};

template <> struct mcp::reflect<Viewport> {
    inline static const auto fields = std::tuple{mcp::field<&Viewport::revision>("revision")};
};

struct EditProposal {
    int revision;
    std::string part_id;
};
template <> struct mcp::reflect<EditProposal> {
    inline static const auto fields =
        std::tuple{mcp::field<&EditProposal::revision>("revision"),
                   mcp::field<&EditProposal::part_id>("partId")};
};

struct RecordQuery {
    int id;
};
template <> struct mcp::reflect<RecordQuery> {
    inline static const auto fields = std::tuple{mcp::field<&RecordQuery::id>("id")};
};
struct Record {
    int id;
    std::string reference;
};
template <> struct mcp::reflect<Record> {
    inline static const auto fields =
        std::tuple{mcp::field<&Record::id>("id"), mcp::field<&Record::reference>("reference")};
};

struct MissingRecord {
    int id;
};
template <> struct mcp::tool_error_traits<MissingRecord> {
    static std::string message(const MissingRecord &) { return "Record was not found"; }
    static mcp::ToolErrorDetails details(const MissingRecord &error) {
        return {"missing_record", "/id", {{"recordId", error.id}}};
    }
};

namespace {
constexpr auto modern = mcp::ProtocolVersion::v2026_07_28;

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::vector<std::byte> demo_png() {
    const mcp::ImageContent pixel{
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jHuoAAAAASUVORK5CYII=",
        "image/png"};
    return pixel.decode_bytes();
}

// This fixture substitutes an in-process exchange for external I/O.
class Exchange {
  public:
    explicit Exchange(mcp::Server &server)
        : client({.send = [&](const mcp::Json &message, auto) {
                      auto result = server.dispatch(
                          session, message, {}, nullptr, [&](const mcp::Json &notification) {
                              incoming.push_back(notification);
                              return true;
                          });
                      if (result) {
                          incoming.push_back(std::move(*result));
                      }
                  },
                  .receive = [&]() -> std::optional<mcp::Json> {
                      if (incoming.empty()) {
                          return std::nullopt;
                      }
                      auto message = std::move(incoming.front());
                      incoming.pop_front();
                      return message;
                  }}) {}
    mcp::Session session;

  private:
    std::deque<mcp::Json> incoming;

  public:
    mcp::Client client;
};

struct ProposeEdit {
    using Input = EditProposal;
    using Output = Viewport;
    using Error = void;
    static constexpr auto name = "propose_edit";
    static constexpr auto description = "Queue an edit for external approval";
};

void assembly(const char *catalog_file) {
    std::ifstream file(catalog_file);
    const auto descriptor = mcp::Json::parse(file);
    std::optional<mcp::TypedTaskHandle<Viewport>> approval;
    std::optional<EditProposal> proposed;
    int revision = 1;
    mcp::Server server("assembly-fixture", "1", mcp::ToolRegistration::while_serving);
    server.enable_tasks(std::make_shared<mcp::TaskStore>());
    server.add_task_tool<ProposeEdit>(
        [&](mcp::TypedTaskHandle<Viewport> pending, const mcp::RequestContext &,
            EditProposal edit) {
            // The application owns the proposal and can finish the Task later.
            proposed = std::move(edit);
            approval = std::move(pending);
        });

    Exchange wire(server);
    (void)wire.client.connect(modern, "assembly-client", "1");
    server.add_raw_tool(descriptor.at("name"), "Inspect the assembly selection",
                        descriptor.at("inputSchema"), [&](const mcp::Json &input) {
                            const auto &selection = input.at("selection");
                            const auto parts = selection.at("partIds").get<std::vector<std::string>>();
                            const auto coordinates = selection.at("coordinateSystem").get<std::string>();
                            if (parts.empty() || (coordinates != "assembly" && coordinates != "part")) {
                                throw mcp::ToolError("Select at least one part and a coordinate system");
                            }
                            return mcp::ToolResult::structured({
                                {"selected", parts.size()}, {"revision", revision}});
                        });
    const auto listed = wire.client.list_tools();
    require(listed.tools.size() == 2, "Dynamic catalog did not expose the new operation");
    const auto inspected = wire.client.call_dynamic(
        "inspect_assembly", {{"selection", {
            {"partIds", {"frame"}}, {"coordinateSystem", "assembly"}}}});
    require(inspected.at("structuredContent").at("selected") == 1,
            "Unexpected assembly selection");

    const auto started = wire.client.call_with_tasks<ProposeEdit>(
        {.revision = 1, .part_id = "frame"});
    const auto &task = std::get<mcp::RemoteTask>(started);
    require(approval && proposed && proposed->revision == revision &&
                proposed->part_id == "frame" &&
                !wire.client.get_task<ProposeEdit>(task.id).result,
            "The edit advanced before approval");
    // Simulate approval from the application. The viewport belongs to the new revision.
    ++revision;
    require(approval->complete(mcp::multimodal_result(Viewport{revision})
                                   .image(demo_png(), "image/png")),
            "Could not complete the approved edit");
    const auto complete = wire.client.get_task<ProposeEdit>(task.id);
    require(complete.result && complete.result->value.revision == 2 &&
                std::holds_alternative<mcp::ImageContent>(complete.result->content_at(0).value()),
            "The approved viewport was not delivered");
}

struct ReadRecord {
    using Input = RecordQuery;
    using Output = Record;
    using Error = MissingRecord;
    static constexpr auto name = "read_record";
    static constexpr auto description = "Read one indexed evidence record";
};

void record_evidence() {
    mcp::Server server("record-fixture", "1");
    const auto record = [](int id) {
        return mcp::multimodal_result(Record{id, "inspection-007"})
            .image(demo_png(), "image/png");
    };
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
    server.add_tool<ReadRecord>([&](RecordQuery query)
        -> std::expected<mcp::MultimodalResult<Record>, MissingRecord> {
        if (query.id != 7) {
            return std::unexpected(MissingRecord{query.id});
        }
        return record(query.id);
    });
#else
    server.add_tool(mcp::ToolDefinition::contextual(
        ReadRecord::name, mcp::schema<RecordQuery>(),
        [&](const mcp::RequestContext &context, const mcp::Json &arguments) {
            const auto query = mcp::decode<RecordQuery>(arguments);
            if (query.id != 7) {
                const MissingRecord error{query.id};
                return mcp::ToolResult::error(
                    mcp::tool_error_traits<MissingRecord>::message(error),
                    mcp::tool_error_traits<MissingRecord>::details(error));
            }
            auto result = record(query.id);
            return mcp::ToolResult::from_content(
                std::move(result.content), mcp::encode(result.value), context.version);
        }, mcp::schema<Record>(mcp::SchemaDirection::Output)));
#endif
    Exchange wire(server);
    (void)wire.client.connect(modern, "record-client", "1");
    const auto found = wire.client.call<ReadRecord>({.id = 7});
    require(found.value.reference == "inspection-007" &&
                std::get<mcp::ImageContent>(found.content_at(0).value()).decode_bytes() == demo_png(),
            "Typed record evidence was not delivered");
    try {
        (void)wire.client.call<ReadRecord>({.id = 8});
    } catch (const mcp::CallError &error) {
        const auto detail = error.tool_error_details();
        require(detail && detail->code == "missing_record" && detail->path == "/id" &&
                    detail->details.at("recordId") == 8,
                "Record error lost its domain data");
        return;
    }
    throw std::runtime_error("Unknown record unexpectedly succeeded");
}

#ifdef MCP_REPRESENTATIVE_HTTP
void scene_panel() {
    using namespace std::chrono_literals;
    constexpr auto scene_uri = "scene://current";
    constexpr auto panel_uri = "ui://scene/panel";
    std::atomic_int brightness{40};
    auto server = std::make_shared<mcp::Server>("scene-fixture", "1");
    server->enable_subscriptions();
    server->add_resource({.uri = scene_uri, .name = "Scene state"},
                        [&](const mcp::RequestContext &) {
                            return std::vector<mcp::ResourceContents>{
                                mcp::TextResourceContents{scene_uri, std::to_string(brightness.load())}};
                        });
    mcp::apps::add_resource(*server, {.uri = panel_uri, .name = "Scene panel"},
                            std::string("<p>Scene brightness and capture</p>"));
    server->add_tool(
        mcp::make_tool("capture_scene", mcp::arguments(mcp::arg<int>("brightness").minimum(0).maximum(100)),
                       [&](int level) {
                           brightness = level;
                           server->notify_resource_updated(scene_uri);
                           return mcp::multimodal_result(level).image(demo_png(), "image/png");
                       }),
        mcp::apps::ToolUi{.resource_uri = panel_uri});

    httplib::Server listener;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
        .mount(listener);
    const auto port = listener.bind_to_any_port("127.0.0.1");
    require(port > 0, "Could not bind the scene fixture");
    std::jthread thread([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { listener.stop(); });
        (void)listener.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    connection.set_read_timeout(3s);
    mcp::HttpClientTransport transport(connection);
    mcp::Client client(transport.transport());
    client.set_client_extensions(mcp::apps::client_extensions());
    (void)client.initialize("scene-client", "1");
    const auto tools = client.list_tools();
    require(tools.tools.size() == 1, "Scene catalog did not expose the capture tool");
    const auto ui = mcp::apps::read_tool_ui(tools.tools.front());
    require(ui && ui->resource_uri == panel_uri, "Scene tool lost its panel association");
    client.subscribe_resource(scene_uri);
    const auto panel = mcp::apps::read_resource(client, panel_uri);
    const auto capture = client.call_dynamic("capture_scene", {{"brightness", 60}});

    std::stop_source stop;
    std::string updated_uri;
    const auto stream = client.listen_resource_updates(
        [&](const mcp::ResourceUpdated &updated) {
            updated_uri = updated.uri;
            stop.request_stop();
        }, mcp::call_args::Timeout{3s}, mcp::call_args::StopToken{stop.get_token()});
    require(panel.html.find("Scene brightness") != std::string::npos &&
                capture.at("content").at(0).at("type") == "image" &&
                stream == mcp::SubscriptionEnd::stopped && updated_uri == scene_uri,
            "Scene capture or update notification was not delivered");
    const auto state = client.read_resource_typed(scene_uri);
    require(std::get<mcp::TextResourceContents>(state.contents.at(0)).text == "60",
            "Scene state did not reflect the edit");
    client.unsubscribe_resource(scene_uri);
    require(client.close(3s), "Scene client did not close");
}

#endif

void signal_acquisition() {
    constexpr auto waveform = "scope://acquisition/channel/1";
    // Four synthetic signed samples as little-endian 16-bit values.
    const std::array data{std::byte{0}, std::byte{0}, std::byte{0x80}, std::byte{0},
                          std::byte{0}, std::byte{0}, std::byte{0x80}, std::byte{0xff}};
    mcp::Server server("acquisition-fixture", "1");
    server.add_resource({.uri = waveform, .name = "Channel 1 samples"},
                        [&](const mcp::RequestContext &) {
                            return std::vector<mcp::ResourceContents>{
                                mcp::BlobResourceContents::from_bytes(
                                    waveform, data, "application/octet-stream")};
                        });
    server.add_tool(mcp::ToolDefinition::contextual(
        "read_acquisition", mcp::arguments().schema(),
        [](const mcp::RequestContext &context, const mcp::Json &) {
            (void)context.report_progress(1, 2, "Samples captured");
            (void)context.report_progress(2, 2, "Summary computed");
            return mcp::ToolResult::structured(
                {{"state", "complete"}, {"sampleCount", 4}, {"peak", 128}});
        }));
    Exchange wire(server);
    (void)wire.client.connect(modern, "acquisition-client", "1");
    std::vector<double> progress;
    const auto state = wire.client.call_dynamic(
        "read_acquisition", mcp::Json::object(),
        mcp::call_args::OnProgress{[&](const mcp::ProgressUpdate &update) {
            progress.push_back(update.progress);
        }});
    const auto samples = wire.client.read_resource_typed(waveform);
    require(state.at("structuredContent").at("state") == "complete" &&
                state.at("structuredContent").at("sampleCount") == 4 &&
                state.at("structuredContent").at("peak") == 128 &&
                progress == std::vector<double>{1, 2} &&
                std::get<mcp::BlobResourceContents>(samples.contents.at(0)).decode_bytes() ==
                    std::vector<std::byte>(data.begin(), data.end()),
            "Acquisition data or progress was not delivered");
}
} // namespace

int main(int argc, char **argv) {
    try {
        const std::string_view profile = argc > 1 ? argv[1] : "";
        if (profile == "assembly" && argc == 3) {
            assembly(argv[2]);
        } else if (profile == "record_evidence" && argc == 2) {
            record_evidence();
#ifdef MCP_REPRESENTATIVE_HTTP
        } else if (profile == "scene_panel" && argc == 2) {
            scene_panel();
#endif
        } else if (profile == "signal_acquisition" && argc == 2) {
            signal_acquisition();
        } else {
            throw std::invalid_argument(
                "Use assembly <catalog.json>, record_evidence, scene_panel, or signal_acquisition");
        }
        std::cout << profile << " passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
