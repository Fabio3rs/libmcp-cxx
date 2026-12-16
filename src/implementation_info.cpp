// Shared accessors of the MCP Implementation object for clientInfo and
// serverInfo. The views never own the JSON they borrow.

#include "protocol_messages.hpp"

#include <mcp/protocol.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mcp {
namespace {

namespace protocol = detail::protocol;

std::optional<std::string_view> info_string(const Json *info,
                                            std::string_view key) {
    if (const auto *value =
            info ? protocol::read_string(*info, key) : nullptr) {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::string_view> info_display_name(const Json *info) {
    if (auto text = info_string(info, "title"); text && !text->empty()) {
        return text;
    }
    auto text = info_string(info, "name");
    return text && !text->empty() ? text : std::nullopt;
}

std::optional<std::vector<Icon>> info_icons(const Json *info) {
    if (!info || !info->is_object()) {
        return std::nullopt;
    }
    const auto icons = info->find("icons");
    if (icons == info->end() || !protocol::valid_icons(*icons)) {
        return std::nullopt;
    }
    return protocol::read_icons(*icons);
}

std::optional<std::string> owned(std::optional<std::string_view> text) {
    if (text) {
        return std::string{*text};
    }
    return std::nullopt;
}

// ClientInfo and ServerInfo intentionally share the Implementation layout.
template <class Info> std::optional<Info> info_snapshot(const Json *info) {
    const auto name = info_string(info, "name");
    const auto version = info_string(info, "version");
    if (!name || !version) {
        return std::nullopt;
    }
    return Info{.name = std::string{*name},
                .version = std::string{*version},
                .title = owned(info_string(info, "title")),
                .description = owned(info_string(info, "description")),
                .website_url = owned(info_string(info, "websiteUrl")),
                .icons = info_icons(info)};
}

Json info_copy(const Json *info) { return info ? *info : Json(nullptr); }

} // namespace

std::optional<std::string_view>
ClientInfoView::string_field(std::string_view key) const {
    return info_string(info_, key);
}

std::optional<std::string_view> ClientInfoView::name() const {
    return string_field("name");
}

std::optional<std::string_view> ClientInfoView::version() const {
    return string_field("version");
}

std::optional<std::string_view> ClientInfoView::title() const {
    return string_field("title");
}

std::optional<std::string_view> ClientInfoView::description() const {
    return string_field("description");
}

std::optional<std::string_view> ClientInfoView::website_url() const {
    return string_field("websiteUrl");
}

std::optional<std::string_view> ClientInfoView::display_name() const {
    return info_display_name(info_);
}

std::optional<std::vector<Icon>> ClientInfoView::icons() const {
    return info_icons(info_);
}

std::optional<ClientInfo> ClientInfoView::snapshot() const {
    return info_snapshot<ClientInfo>(info_);
}

Json ClientInfoView::copy_json() const { return info_copy(info_); }

std::optional<std::string_view> ServerInfoView::name() const {
    return info_string(info_, "name");
}

std::optional<std::string_view> ServerInfoView::version() const {
    return info_string(info_, "version");
}

std::optional<std::string_view> ServerInfoView::title() const {
    return info_string(info_, "title");
}

std::optional<std::string_view> ServerInfoView::description() const {
    return info_string(info_, "description");
}

std::optional<std::string_view> ServerInfoView::website_url() const {
    return info_string(info_, "websiteUrl");
}

std::optional<std::string_view> ServerInfoView::display_name() const {
    return info_display_name(info_);
}

std::optional<std::vector<Icon>> ServerInfoView::icons() const {
    return info_icons(info_);
}

std::optional<ServerInfo> ServerInfoView::snapshot() const {
    return info_snapshot<ServerInfo>(info_);
}

Json ServerInfoView::copy_json() const { return info_copy(info_); }

} // namespace mcp
