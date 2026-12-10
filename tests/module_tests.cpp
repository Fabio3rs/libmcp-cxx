#include <optional>
#include <tuple>

import mcp;

struct Input {
    int value;
};

template<>
struct mcp::reflect<Input> {
    inline static const auto fields = std::tuple{mcp::field<&Input::value>("value").minimum(1).maximum(21)};
};

static_assert(mcp::field_count_v<const Input&> == 1);
static_assert(mcp::find_field_index<Input, &Input::value>() == 0);
static_assert(mcp::type_list_contains_v<mcp::field_list_t<Input>, mcp::field_t<Input, 0>>);

int main() {
    mcp::Server server{"module-test", "1"};
    server.add_tool<Input>("double", "Double an integer",
        [](const Input& input) { return 2 * input.value; });
    const auto json = mcp::encode(Input{21});
    const auto decoded = mcp::decode<Input>(json);
    return mcp::get_field<0>(decoded) == 21 ? 0 : 1;
}
