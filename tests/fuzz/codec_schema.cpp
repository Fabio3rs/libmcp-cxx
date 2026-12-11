#include "fuzz_values.hpp"
#include "schema_compatibility.hpp"

#include <mcp/json_text.hpp>
#include <mcp/server.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                      std::size_t size) {
    if (size > 4096) {
        return 0;
    }
    mcp::Json document;
    try {
        document = mcp::parse_message(
            {reinterpret_cast<const char *>(data), size}, 32);
    } catch (const mcp::ParseError &) {
        return 0;
    }

    const auto verify_reflexivity = [](const mcp::Json &schema) {
        if (mcp::detail::compare_schema_subset(schema, schema).status ==
            mcp::Compatibility::incompatible) {
            std::abort();
        }
    };
    verify_reflexivity(document);
    if (document.is_array() && document.size() == 2) {
        (void)mcp::detail::compare_schema_subset(document[0], document[1]);
    }

    std::optional<mcp_fuzz::Batch> value;
    try {
        value.emplace(mcp::decode<mcp_fuzz::Batch>(document));
    } catch (const mcp::ValidationError &) {
        return 0;
    }
    const auto encoded = mcp::encode(*value);
    if (mcp::encode(mcp::decode_output<mcp_fuzz::Batch>(encoded)) != encoded ||
        mcp::parse_message(mcp::encode_json_text(*value)) != encoded) {
        std::abort();
    }
    return 0;
}
