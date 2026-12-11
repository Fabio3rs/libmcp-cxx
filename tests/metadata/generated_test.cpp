#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#ifdef MCP_TEST_IMPORT
import mcp;
#else
#include <mcp/server.hpp>
#endif

namespace metadata_test {

struct Record {
    int id;
    std::optional<std::string> label;
    bool status = true;
};

} // namespace metadata_test

#include "record_metadata.hpp"

int main() {
    using metadata_test::Record;
    static_assert(mcp::field_count_v<Record> == 3);
    const auto value = mcp::decode<Record>(mcp::Json{{"identifier", 42}});
    if (value.id != 42 || value.label || !value.status) {
        return 1;
    }
    if (mcp::encode_input(value) != mcp::Json{{"id", 42}}) {
        return 1;
    }
    if (mcp::encode(value) != mcp::Json{{"status", true}}) {
        return 1;
    }

    mcp::Server server{"generated-metadata", "1"};
    server.add_tool<Record>("metadata", "", [](Record input) { return input; });
    const auto tool = server.list_tools()["tools"][0];
    if (tool["inputSchema"]["properties"].contains("status") ||
        tool["outputSchema"]["properties"].contains("id")) {
        return 1;
    }
    return tool["outputSchema"]["properties"]["label"]["description"] ==
                   "Rótulo \"wire\""
               ? 0
               : 1;
}
