#pragma once

#include <mcp/protocol.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <string_view>

namespace mcp::detail::trace {

inline bool lower_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

inline bool traceparent(std::string_view value) {
    if (value.size() < 55 || value.size() > 512 ||
        value[2] != '-' || value[35] != '-' || value[52] != '-') {
        return false;
    }
    const auto version = value.substr(0, 2);
    const auto trace_id = value.substr(3, 32);
    const auto parent_id = value.substr(36, 16);
    if (version == "ff" || !std::ranges::all_of(version, lower_hex) ||
        !std::ranges::all_of(trace_id, lower_hex) ||
        !std::ranges::all_of(parent_id, lower_hex) ||
        trace_id.find_first_not_of('0') == std::string_view::npos ||
        parent_id.find_first_not_of('0') == std::string_view::npos ||
        !std::ranges::all_of(value.substr(53, 2), lower_hex)) {
        return false;
    }
    if (value.size() == 55) {
        return true;
    }
    return version != "00" && value[55] == '-' && value.size() > 56 &&
           std::ranges::all_of(value.substr(56),
                               [](char c) { return c >= '!' && c <= '~'; });
}

inline std::string_view trim_ows(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

inline bool tracestate_key(std::string_view key) {
    const auto alpha = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto tail = [&](char c) {
        return alpha(c) || digit(c) || std::string_view("_-*/").contains(c);
    };
    const auto at = key.find('@');
    if (at == std::string_view::npos) {
        return !key.empty() && key.size() <= 256 && alpha(key.front()) &&
               std::ranges::all_of(key, tail);
    }
    const auto tenant = key.substr(0, at);
    const auto system = key.substr(at + 1);
    return !tenant.empty() && tenant.size() <= 241 &&
           (alpha(tenant.front()) || digit(tenant.front())) &&
           std::ranges::all_of(tenant, tail) &&
           !system.empty() && system.size() <= 14 && alpha(system.front()) &&
           std::ranges::all_of(system, tail);
}

inline bool tracestate(std::string_view value) {
    if (value.size() > 32 * 516) {
        return false;
    }
    std::array<std::string_view, 32> keys{};
    std::size_t count = 0;
    for (const auto part : value | std::views::split(',')) {
        if (++count > keys.size()) {
            return false;
        }
        const auto entry = trim_ows({part.begin(), part.end()});
        if (entry.empty()) {
            continue;
        }
        const auto equals = entry.find('=');
        if (equals == std::string_view::npos) {
            return false;
        }
        const auto key = entry.substr(0, equals);
        const auto data = entry.substr(equals + 1);
        if (!tracestate_key(key) || std::ranges::find(keys, key) != keys.end() ||
            data.empty() || data.size() > 256 ||
            !std::ranges::all_of(data, [](char c) {
                return c >= ' ' && c <= '~' && c != '=';
            })) {
            return false;
        }
        keys[count - 1] = key;
    }
    return true;
}

inline bool baggage_value(std::string_view value) {
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto c = value[i];
        if (c == '%') {
            const auto hex = [](char digit) {
                return lower_hex(digit) || (digit >= 'A' && digit <= 'F');
            };
            if (value.size() - i < 3 || !hex(value[i + 1]) || !hex(value[i + 2])) {
                return false;
            }
            i += 2;
        } else if (c < '!' || c > '~' || std::string_view("\";,\\").contains(c)) {
            return false;
        }
    }
    return true;
}

inline bool baggage(std::string_view value) {
    if (value.empty() || value.size() > 8192) {
        return false;
    }
    std::size_t count = 0;
    for (const auto member : value | std::views::split(',')) {
        if (++count > 64) {
            return false;
        }
        bool first = true;
        for (const auto part : member | std::views::split(';')) {
            const std::string_view entry(part.begin(), part.end());
            const auto equals = entry.find('=');
            const auto key = trim_ows(entry.substr(0, equals));
            if (key.empty() || !std::ranges::all_of(key, [](char c) {
                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') ||
                           std::string_view("!#$%&'*+-.^_`|~").contains(c);
                }) ||
                (equals == std::string_view::npos
                     ? first : !baggage_value(trim_ows(entry.substr(equals + 1))))) {
                return false;
            }
            first = false;
        }
        if (first) {
            return false;
        }
    }
    return true;
}

inline bool valid(const TraceContext &context) {
    return (!context.traceparent || traceparent(*context.traceparent)) &&
           (!context.tracestate ||
            (context.traceparent && tracestate(*context.tracestate))) &&
           (!context.baggage || baggage(*context.baggage));
}

inline std::optional<TraceContext> read(const Json &metadata) {
    const auto field = [&](const char *name, auto validate) -> std::optional<std::string> {
        const auto value = metadata.find(name);
        if (value != metadata.end() && value->is_string() &&
            validate(value->get_ref<const std::string &>())) {
            return value->get<std::string>();
        }
        return std::nullopt;
    };
    TraceContext context;
    context.traceparent = field("traceparent", traceparent);
    if (context.traceparent) {
        context.tracestate = field("tracestate", tracestate);
    }
    context.baggage = field("baggage", baggage);
    if (!context.traceparent && !context.baggage) {
        return std::nullopt;
    }
    return context;
}

} // namespace mcp::detail::trace
