#include "apps_uri.hpp"
#include <mcp/apps.hpp>

#include <cstring>

namespace mcp::apps {

Resource read_resource(Client &client, std::string_view uri,
                       const CallOptions &options, std::size_t max_html_bytes) {
    mcp::detail::validate_app_uri(uri);
    auto reply = client.read_resource_typed(uri, options);
    std::optional<Resource> result;
    for (auto &item : reply.contents) {
        std::visit([&](auto &content) {
            if (content.uri != uri) {
                return;
            }
            if (result || content.mime_type != mime_type) {
                throw CallError(CallError::Kind::invalid_result,
                                "Invalid MCP Apps resource content", {}, reply.response);
            }
            using T = std::remove_cvref_t<decltype(content)>;
            if constexpr (std::is_same_v<T, TextResourceContents>) {
                if (content.text.size() > max_html_bytes) {
                    throw CallError(CallError::Kind::response_too_large,
                                    "MCP Apps HTML exceeds the byte limit");
                }
                result.emplace(std::move(content.text), std::move(content.meta));
            } else {
                try {
                    const auto bytes = content.decode_bytes(max_html_bytes);
                    std::string html(bytes.size(), '\0');
                    if (!bytes.empty()) {
                        std::memcpy(html.data(), bytes.data(), bytes.size());
                    }
                    result.emplace(std::move(html), std::move(content.meta));
                } catch (const std::length_error &) {
                    throw CallError(CallError::Kind::response_too_large,
                                    "MCP Apps HTML exceeds the byte limit");
                } catch (const std::invalid_argument &) {
                    throw CallError(CallError::Kind::invalid_result,
                                    "Invalid MCP Apps resource blob", {}, reply.response);
                }
            }
        }, item);
    }
    if (!result) {
        throw CallError(CallError::Kind::invalid_result,
                        "Missing MCP Apps resource content", {}, std::move(reply.response));
    }
    return std::move(*result);
}

} // namespace mcp::apps
