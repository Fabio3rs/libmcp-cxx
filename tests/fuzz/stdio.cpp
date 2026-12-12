#include <mcp/stdio.hpp>

#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                      std::size_t size) {
    if (size > 4096) {
        return 0;
    }
    static const mcp::Server server{"stdio-fuzz", "1"};
    std::string bytes(reinterpret_cast<const char *>(data), size);
    bytes +=
        "\n{\"jsonrpc\":\"2.0\",\"id\":\"final-ping\",\"method\":\"ping\"}\n";
    std::istringstream input(std::move(bytes));
    std::ostringstream output;
    constexpr std::size_t response_limit = 1024;
    if (mcp::run_stdio(server, input, output,
                       {.max_message_bytes = 512, .max_json_depth = 24,
                        .max_response_bytes = response_limit}) != 0) {
        std::abort();
    }

    std::istringstream replies(std::move(output).str());
    mcp::Json last;
    for (std::string line; std::getline(replies, line);) {
        if (line.size() > response_limit) {
            std::abort();
        }
        last = mcp::parse_message(line);
        if (!last.is_object() || last.value("jsonrpc", "") != "2.0" ||
            !last.contains("id")) {
            std::abort();
        }
    }
    if (last.at("id") != "final-ping" ||
        last.at("result") != mcp::Json::object()) {
        std::abort();
    }
    return 0;
}
