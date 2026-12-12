#include <mcp/tool.hpp>

#include "protocol_messages.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <cstdint>

namespace mcp {
namespace {

constexpr std::string_view base64_alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

constexpr int invalid_digit = -1;
constexpr auto base64_digits = [] {
    std::array<int, 256> digits{};
    digits.fill(invalid_digit);
    for (std::size_t index = 0; index < base64_alphabet.size(); ++index) {
        digits[static_cast<unsigned char>(base64_alphabet[index])] =
            static_cast<int>(index);
    }
    return digits;
}();

std::string encode_bytes(std::span<const std::byte> bytes) {
    std::string result;
    const auto groups = bytes.size() / 3 + (bytes.size() % 3 != 0);
    if (groups > result.max_size() / 4) {
        throw std::length_error("Base64 output is too large");
    }
    result.reserve(groups * 4);
    while (!bytes.empty()) {
        const auto count = (std::min)(bytes.size(), std::size_t{3});
        std::uint32_t value = 0;
        for (std::size_t index = 0; index < count; ++index) {
            value |= std::to_integer<std::uint32_t>(bytes[index])
                     << (16 - 8 * index);
        }
        result.push_back(base64_alphabet[(value >> 18) & 63]);
        result.push_back(base64_alphabet[(value >> 12) & 63]);
        result.push_back(count > 1 ? base64_alphabet[(value >> 6) & 63] : '=');
        result.push_back(count > 2 ? base64_alphabet[value & 63] : '=');
        bytes = bytes.subspan(count);
    }
    return result;
}

std::vector<std::byte> decode_payload(std::string_view input,
                                      std::size_t max_bytes) {
    if (input.empty()) {
        return {};
    }
    if (input.size() % 4 != 0) {
        throw std::invalid_argument("Invalid Base64 length");
    }
    const std::size_t padding =
        input.ends_with("==") ? 2 : (input.ends_with('=') ? 1 : 0);
    const auto size = input.size() / 4 * 3 - padding;
    if (size > max_bytes) {
        throw std::length_error("Decoded content exceeds its byte limit");
    }
    std::vector<std::byte> result;
    result.reserve(size);
    while (!input.empty()) {
        const auto count = input.size() == 4 ? 4 - padding : 4;
        std::uint32_t value = 0;
        for (std::size_t index = 0; index < count; ++index) {
            const auto digit =
                base64_digits[static_cast<unsigned char>(input[index])];
            if (digit == invalid_digit) {
                throw std::invalid_argument(
                    "Invalid Base64 character or padding");
            }
            value |= static_cast<std::uint32_t>(digit) << (18 - 6 * index);
        }
        if ((count == 2 && (value & 0xffff) != 0) ||
            (count == 3 && (value & 0xff) != 0)) {
            throw std::invalid_argument("Invalid Base64 padding bits");
        }
        result.push_back(static_cast<std::byte>((value >> 16) & 0xff));
        if (count > 2) {
            result.push_back(static_cast<std::byte>((value >> 8) & 0xff));
        }
        if (count > 3) {
            result.push_back(static_cast<std::byte>(value & 0xff));
        }
        input.remove_prefix(4);
    }
    return result;
}

template <class T>
std::optional<T> read_optional(const Json &item, const char *key) {
    const auto field = item.find(key);
    return field == item.end() ? std::nullopt : std::optional{field->get<T>()};
}

std::optional<Json> read_object(const Json &item, const char *key) {
    if (!detail::protocol::optional_object_member(item, key)) {
        throw std::invalid_argument("Invalid MCP content metadata");
    }
    return read_optional<Json>(item, key);
}

ContentMetadata read_metadata(const Json &item) {
    ContentMetadata metadata{.meta = read_object(item, "_meta")};
    if (const auto object = read_object(item, "annotations")) {
        ContentAnnotations annotations;
        if (const auto roles = read_optional<std::vector<std::string>>(*object, "audience")) {
            annotations.audience.emplace();
            for (const auto &role : *roles) {
                if (role != "user" && role != "assistant") {
                    throw std::invalid_argument("Invalid MCP content audience");
                }
                annotations.audience->push_back(
                    role == "user" ? ContentRole::user : ContentRole::assistant);
            }
        }
        if (const auto priority = object->find("priority"); priority != object->end()) {
            if (!priority->is_number()) {
                throw std::invalid_argument("Invalid MCP content priority");
            }
            annotations.priority = priority->get<double>();
        }
        if (annotations.priority &&
            (!std::isfinite(*annotations.priority) || *annotations.priority < 0 ||
             *annotations.priority > 1)) {
            throw std::invalid_argument("Invalid MCP content priority");
        }
        annotations.last_modified = read_optional<std::string>(*object, "lastModified");
        metadata.annotations = std::move(annotations);
    }
    return metadata;
}

Icon read_icon(const Json &value) {
    Icon icon{.src = value.at("src").get<std::string>(),
              .mime_type = read_optional<std::string>(value, "mimeType"),
              .sizes = read_optional<std::vector<std::string>>(value, "sizes")};
    if (const auto theme = read_optional<std::string>(value, "theme")) {
        if (*theme != "light" && *theme != "dark") {
            throw std::invalid_argument("Invalid MCP icon theme");
        }
        icon.theme = *theme == "light" ? IconTheme::light : IconTheme::dark;
    }
    return icon;
}

ResourceLink read_resource_link(const Json &item, ContentMetadata metadata) {
    ResourceLink link{.uri = item.at("uri").get<std::string>(),
                      .name = item.at("name").get<std::string>(),
                      .title = read_optional<std::string>(item, "title"),
                      .description = read_optional<std::string>(item, "description"),
                      .mime_type = read_optional<std::string>(item, "mimeType"),
                      .metadata = std::move(metadata)};
    if (const auto size = item.find("size"); size != item.end()) {
        if (!size->is_number_integer() ||
            (!size->is_number_unsigned() && size->get<std::int64_t>() < 0)) {
            throw std::invalid_argument("Invalid MCP resource size");
        }
        link.size = size->get<std::uint64_t>();
    }
    if (const auto icons = item.find("icons"); icons != item.end()) {
        if (!icons->is_array()) {
            throw std::invalid_argument("Invalid MCP resource icons");
        }
        link.icons.emplace();
        for (const auto &icon : *icons) {
            link.icons->push_back(read_icon(icon));
        }
    }
    return link;
}

} // namespace

ImageContent ImageContent::from_bytes(std::span<const std::byte> bytes,
                                      std::string mime_type) {
    return {encode_bytes(bytes), std::move(mime_type)};
}

std::vector<std::byte> ImageContent::decode_bytes(std::size_t max_bytes) const {
    return decode_payload(data, max_bytes);
}

AudioContent AudioContent::from_bytes(std::span<const std::byte> bytes,
                                      std::string mime_type) {
    return {encode_bytes(bytes), std::move(mime_type)};
}

std::vector<std::byte> AudioContent::decode_bytes(std::size_t max_bytes) const {
    return decode_payload(data, max_bytes);
}

BlobResourceContents
BlobResourceContents::from_bytes(std::string uri,
                                 std::span<const std::byte> bytes,
                                 std::optional<std::string> mime_type) {
    return {std::move(uri), encode_bytes(bytes), std::move(mime_type)};
}

std::vector<std::byte>
BlobResourceContents::decode_bytes(std::size_t max_bytes) const {
    return decode_payload(blob, max_bytes);
}

ResourceContents decode_resource_contents(const Json &item) {
    try {
        auto uri = item.at("uri").get<std::string>();
        auto mime = read_optional<std::string>(item, "mimeType");
        auto meta = read_object(item, "_meta");
        if (item.contains("text") == item.contains("blob")) {
            throw std::invalid_argument("Expected exactly one MCP resource payload");
        }
        if (item.contains("text")) {
            return TextResourceContents{std::move(uri), item.at("text").get<std::string>(),
                                        std::move(mime), std::move(meta)};
        }
        return BlobResourceContents{std::move(uri), item.at("blob").get<std::string>(),
                                    std::move(mime), std::move(meta)};
    } catch (const Json::exception &) {
        throw std::invalid_argument("Invalid MCP resource contents");
    }
}

std::optional<Content> decode_content(const Json &item) {
    try {
        const auto &type = item.at("type").get_ref<const std::string &>();
        if (type != "text" && type != "image" && type != "audio" &&
            type != "resource_link" && type != "resource") {
            return std::nullopt;
        }
        auto metadata = read_metadata(item);
        if (type == "text") {
            return TextContent{item.at("text").get<std::string>(), std::move(metadata)};
        }
        if (type == "image") {
            return ImageContent{item.at("data").get<std::string>(),
                                item.at("mimeType").get<std::string>(), std::move(metadata)};
        }
        if (type == "audio") {
            return AudioContent{item.at("data").get<std::string>(),
                                item.at("mimeType").get<std::string>(), std::move(metadata)};
        }
        if (type == "resource_link") {
            return read_resource_link(item, std::move(metadata));
        }
        return EmbeddedResource{decode_resource_contents(item.at("resource")),
                                std::move(metadata)};
    } catch (const Json::exception &) {
        throw std::invalid_argument("Invalid MCP content block");
    }
}

} // namespace mcp
