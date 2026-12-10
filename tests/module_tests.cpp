#include <optional>
#include <tuple>
#include <utility>

import mcp;

struct Input {
    int value;
    mcp::presence<int> adjustment;
};

template<>
struct mcp::reflect<Input> {
    inline static const auto fields = std::tuple{
        mcp::field<&Input::value>("value").minimum(1).maximum(21),
        mcp::field<&Input::adjustment>("adjustment").output_only(),
    };
};

static_assert(mcp::field_count_v<const Input&> == 2);
static_assert(mcp::find_field_index<Input, &Input::value>() == 0);
static_assert(mcp::type_list_contains_v<mcp::field_list_t<Input>, mcp::field_t<Input, 0>>);

int main() {
    mcp::Server server{"module-test", "1"};
    server.add_tool<Input>("project", "Project the input onto the output contract",
        [](Input input) { return input; });
    mcp::ToolGroup group;
    group.add(mcp::make_tool("z_sum", mcp::args("a", "b"), [](int a, int b) { return a + b; }).read_only());
    server.add_tools(std::move(group));
    const auto input = mcp::schema<Input>(mcp::SchemaDirection::Input);
    const auto output = mcp::schema<Input>(mcp::SchemaDirection::Output);
    if (input.at("properties").contains("adjustment") || !output.at("properties").contains("adjustment")) return 1;
    const auto advertised = server.list_tools().at("tools").at(0);
    if (advertised.at("inputSchema") != input || advertised.at("outputSchema") != output) return 1;
    const auto json = mcp::encode(Input{21});
    const auto decoded = mcp::decode<Input>(json);
    return mcp::get_field<0>(decoded) == 21 && decoded.adjustment.is_missing() ? 0 : 1;
}
