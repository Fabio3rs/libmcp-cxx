#include "fuzz_values.hpp"

#include <mcp/server.hpp>

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {

std::optional<mcp::Json> reference_parse(std::string_view bytes) {
    std::vector<std::unordered_set<std::string>> objects;
    const auto callback = [&](int depth, mcp::Json::parse_event_t event,
                              mcp::Json &parsed) {
        using Event = mcp::Json::parse_event_t;
        if (depth > 32) {
            throw mcp::ParseError("depth");
        }
        if (event == Event::object_start) {
            objects.emplace_back();
        } else if (event == Event::object_end) {
            objects.pop_back();
        } else if (event == Event::key &&
                   !objects.back().insert(parsed.get<std::string>()).second) {
            throw mcp::ParseError("duplicate");
        }
        return true;
    };
    try {
        return mcp::Json::parse(bytes.begin(), bytes.end(), callback);
    } catch (const mcp::ParseError &) {
        return std::nullopt;
    } catch (const mcp::Json::exception &) {
        return std::nullopt;
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                      std::size_t size) {
    if (size > 4096) {
        return 0;
    }
    const std::string_view bytes(reinterpret_cast<const char *>(data), size);
    const auto reference = reference_parse(bytes);
    mcp::Json message;
    try {
        message = mcp::parse_message(bytes, 32);
    } catch (const mcp::ParseError &) {
        if (reference) {
            std::abort();
        }
        return 0;
    }
    if (!reference || reference->dump() != message.dump()) {
        std::abort();
    }
    if (mcp::parse_message(message.dump(), 32) != message) {
        std::abort();
    }

    static const auto server = [] {
        mcp::Server result{"fuzz", "1"};
        result.add_tool<mcp_fuzz::Batch>(
            "echo", "", [](mcp_fuzz::Batch args) { return args; });
        result.tool("count", mcp::args("n"), [](std::uint8_t n) { return n; });
        return result;
    }();
    for (const auto phase :
         {mcp::Session::Phase::fresh, mcp::Session::Phase::initialized,
          mcp::Session::Phase::ready}) {
        mcp::Session session{phase};
        const auto reply = server.dispatch(session, message);
        if (!reply) {
            continue;
        }
        if (reply->at("jsonrpc") != "2.0" || !reply->contains("id") ||
            reply->contains("result") == reply->contains("error") ||
            mcp::parse_message(reply->dump(), 64) != *reply) {
            std::abort();
        }
    }
    return 0;
}
