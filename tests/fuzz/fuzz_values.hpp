#pragma once

#include <mcp/client.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace mcp_fuzz {

struct Item {
    std::uint8_t value;
    std::optional<std::string> tag;
};

using Detail =
    std::variant<std::tuple<std::int16_t, bool>,
                 std::map<std::string, std::array<std::optional<int>, 2>>>;

struct Batch {
    std::vector<Item> items;
    mcp::presence<int> limit;
    std::optional<Detail> detail;
};

} // namespace mcp_fuzz

template <> struct mcp::variant_tags<mcp_fuzz::Detail> {
    inline static constexpr std::array<std::string_view, 2> names{"tuple",
                                                                  "map"};
};

template <> struct mcp::reflect<mcp_fuzz::Item> {
    inline static const auto fields = std::tuple{
        mcp::field<&mcp_fuzz::Item::value>("value").alias("n").maximum(240),
        mcp::field<&mcp_fuzz::Item::tag>("tag").omittable().max_length(24),
    };
};

template <> struct mcp::reflect<mcp_fuzz::Batch> {
    inline static const auto fields = std::tuple{
        mcp::field<&mcp_fuzz::Batch::items>("items"),
        mcp::field<&mcp_fuzz::Batch::limit>("limit").omittable().minimum(0),
        mcp::field<&mcp_fuzz::Batch::detail>("detail").omittable(),
    };
};
