#pragma once

#include <mcp/client.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mcp_fuzz {

struct Item {
    std::uint8_t value;
    std::optional<std::string> tag;
};

struct Batch {
    std::vector<Item> items;
    mcp::presence<int> limit;
};

} // namespace mcp_fuzz

template<>
struct mcp::reflect<mcp_fuzz::Item> {
    inline static const auto fields = std::tuple{
        mcp::field<&mcp_fuzz::Item::value>("value").alias("n").maximum(240),
        mcp::field<&mcp_fuzz::Item::tag>("tag").omittable().max_length(24),
    };
};

template<>
struct mcp::reflect<mcp_fuzz::Batch> {
    inline static const auto fields = std::tuple{
        mcp::field<&mcp_fuzz::Batch::items>("items"),
        mcp::field<&mcp_fuzz::Batch::limit>("limit").omittable().minimum(0),
    };
};
