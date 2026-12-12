#include "apps_uri.hpp"
#include "json_string.hpp"
#include <mcp/apps.hpp>

#include <algorithm>

namespace mcp::apps {
namespace {

Json wire_metadata(const ResourceMetadata &metadata) {
    auto ui = Json::object();
    if (metadata.csp) {
        const auto &csp = *metadata.csp;
        ui["csp"] = {{"connectDomains", csp.connect_domains},
                     {"resourceDomains", csp.resource_domains},
                     {"frameDomains", csp.frame_domains},
                     {"baseUriDomains", csp.base_uri_domains}};
    }
    if (metadata.permissions) {
        const auto &permissions = *metadata.permissions;
        auto &wire = ui["permissions"] = Json::object();
        for (const auto &[name, requested] :
             {std::pair{"camera", permissions.camera},
              std::pair{"microphone", permissions.microphone},
              std::pair{"geolocation", permissions.geolocation},
              std::pair{"clipboardWrite", permissions.clipboard_write}}) {
            if (requested) {
                wire[name] = Json::object();
            }
        }
    }
    if (metadata.domain) {
        ui["domain"] = *metadata.domain;
    }
    if (metadata.prefers_border) {
        ui["prefersBorder"] = *metadata.prefers_border;
    }
    return ui;
}

} // namespace

Json client_extensions() {
    return {{std::string(extension_id), {{"mimeTypes", Json::array({mime_type})}}}};
}

bool supports(const Json &capabilities) {
    const auto extensions = capabilities.find("extensions");
    if (extensions == capabilities.end() || !extensions->is_object()) {
        return false;
    }
    const auto extension = extensions->find(extension_id);
    if (extension == extensions->end() || !extension->is_object()) {
        return false;
    }
    const auto types = extension->find("mimeTypes");
    return types != extension->end() && types->is_array() &&
           std::ranges::any_of(*types, [](const Json &type) {
               return mcp::detail::json_string_equals(type, mime_type);
           });
}

void ToolUi::operator()(ToolDefinition &tool) const {
    auto metadata = tool.metadata().value_or(Json::object());
    auto &ui = metadata["ui"];
    if (ui.is_null()) {
        ui = Json::object();
    } else if (!ui.is_object()) {
        throw std::invalid_argument("MCP Apps tool UI metadata must be an object");
    }
    if (resource_uri) {
        mcp::detail::validate_app_uri(*resource_uri);
        ui["resourceUri"] = *resource_uri;
    }
    if (visibility) {
        auto &values = ui["visibility"] = Json::array();
        for (const auto value : *visibility) {
            values.push_back(value == ToolVisibility::model ? "model" : "app");
        }
    }
    tool.metadata(std::move(metadata));
}

std::optional<ToolUi> read_tool_ui(const RemoteTool &tool) {
    const auto metadata = tool.descriptor.find("_meta");
    if (metadata == tool.descriptor.end() || !metadata->contains("ui")) {
        return std::nullopt;
    }
    try {
        const auto &ui = metadata->at("ui");
        if (!ui.is_object()) {
            throw std::invalid_argument("Invalid MCP Apps tool metadata");
        }
        ToolUi result;
        if (ui.contains("resourceUri")) {
            result.resource_uri = ui.at("resourceUri").get<std::string>();
            mcp::detail::validate_app_uri(*result.resource_uri);
        }
        if (ui.contains("visibility")) {
            const auto values = ui.at("visibility").get<std::vector<std::string>>();
            result.visibility.emplace();
            for (const auto &value : values) {
                if (value != "model" && value != "app") {
                    throw std::invalid_argument("Invalid MCP Apps tool visibility");
                }
                result.visibility->push_back(
                    value == "model" ? ToolVisibility::model : ToolVisibility::app);
            }
        }
        return result;
    } catch (const Json::exception &) {
        throw std::invalid_argument("Invalid MCP Apps tool metadata");
    }
}

void add_resource(Server &server, ResourceLink descriptor, std::string html,
                  ResourceMetadata metadata, std::vector<std::string> required_scopes) {
    add_resource(server, std::move(descriptor),
                 [html = std::move(html)](const RequestContext &) { return html; },
                 std::move(metadata), std::move(required_scopes));
}

void add_resource(Server &server, ResourceLink descriptor, ResourceRenderer render,
                  ResourceMetadata metadata, std::vector<std::string> required_scopes) {
    if (!render) {
        throw std::invalid_argument("MCP Apps requires an HTML resource renderer");
    }
    mcp::detail::validate_app_uri(descriptor.uri);
    descriptor.mime_type = mime_type;
    auto meta = descriptor.metadata.meta.value_or(Json::object());
    if (!meta.is_object()) {
        throw std::invalid_argument("MCP Apps resource metadata must be an object");
    }
    auto &ui = meta["ui"];
    if (ui.is_null()) {
        ui = Json::object();
    } else if (!ui.is_object()) {
        throw std::invalid_argument("MCP Apps UI metadata must be an object");
    }
    ui.update(wire_metadata(metadata));
    descriptor.metadata.meta = meta;
    auto uri = descriptor.uri;
    server.add_resource(
        std::move(descriptor),
        [uri = std::move(uri), render = std::move(render),
         meta = std::move(meta)](const RequestContext &context) mutable {
            return std::vector<ResourceContents>{TextResourceContents{
                uri, render(context), std::string(mime_type), meta}};
        },
        std::move(required_scopes));
}

} // namespace mcp::apps
