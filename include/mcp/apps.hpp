#pragma once

#include <mcp/client.hpp>
#include <mcp/server.hpp>

namespace mcp::apps {

inline constexpr std::string_view extension_id = "io.modelcontextprotocol/ui";
inline constexpr std::string_view mime_type = "text/html;profile=mcp-app";

enum class ToolVisibility { model, app };

struct ToolUi {
    std::optional<std::string> resource_uri{};
    std::optional<std::vector<ToolVisibility>> visibility{};

    MCP_CORE_API void operator()(ToolDefinition &tool) const;
};

[[nodiscard]] MCP_CORE_API Json client_extensions();
[[nodiscard]] MCP_CORE_API bool supports(const Json &capabilities);
[[nodiscard]] MCP_CORE_API std::optional<ToolUi> read_tool_ui(const RemoteTool &tool);

struct ResourceCsp {
    std::vector<std::string> connect_domains;
    std::vector<std::string> resource_domains;
    std::vector<std::string> frame_domains;
    std::vector<std::string> base_uri_domains;
};

struct ResourcePermissions {
    bool camera = false;
    bool microphone = false;
    bool geolocation = false;
    bool clipboard_write = false;
};

struct ResourceMetadata {
    std::optional<ResourceCsp> csp{};
    std::optional<ResourcePermissions> permissions{};
    std::optional<std::string> domain{};
    std::optional<bool> prefers_border{};
};

struct Resource {
    std::string html;
    std::optional<Json> metadata;
};

// Publish presentation content supplied by the application. The existing
// resource registry applies the supplied authorization scopes.
MCP_CORE_API void add_resource(Server &server, ResourceLink descriptor,
                               std::string html, ResourceMetadata metadata = {},
                               std::vector<std::string> required_scopes = {});

using ResourceRenderer = detail::move_only_function<std::string(const RequestContext &)>;

// Render the asset after the resource registry has authorized the request.
MCP_CORE_API void add_resource(Server &server, ResourceLink descriptor,
                               ResourceRenderer render, ResourceMetadata metadata = {},
                               std::vector<std::string> required_scopes = {});

[[nodiscard]] MCP_CORE_API Resource
read_resource(Client &client, std::string_view uri, const CallOptions &options = {},
              std::size_t max_html_bytes = detail::default_message_bytes);

} // namespace mcp::apps
