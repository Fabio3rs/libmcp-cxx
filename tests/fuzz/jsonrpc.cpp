#include "fuzz_values.hpp"

#include <mcp/server.hpp>

#include <cstdlib>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size > 4096) return 0;
    mcp::Json message;
    try {
        message = mcp::parse_message({reinterpret_cast<const char*>(data), size}, 32);
    } catch (const mcp::ParseError&) {
        return 0;
    }
    if (mcp::parse_message(message.dump(), 32) != message) std::abort();

    static const auto server = [] {
        mcp::Server result{"fuzz", "1"};
        result.add_tool<mcp_fuzz::Batch>("echo", "", [](mcp_fuzz::Batch args) { return args; });
        result.tool("count", mcp::args("n"), [](std::uint8_t n) { return n; });
        return result;
    }();
    for (const auto phase : {mcp::Session::Phase::fresh, mcp::Session::Phase::initialized,
                             mcp::Session::Phase::ready}) {
        mcp::Session session{phase};
        const auto reply = server.dispatch(session, message);
        if (!reply) continue;
        if (reply->at("jsonrpc") != "2.0" || !reply->contains("id") ||
            reply->contains("result") == reply->contains("error") ||
            mcp::parse_message(reply->dump(), 64) != *reply) std::abort();
    }
    return 0;
}
