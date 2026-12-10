#include <tuple>

import mcp;

struct Input {
    int value;
};

template<>
struct mcp::reflect<Input> {
    inline static const auto fields = std::tuple{mcp::field<&Input::value>("value")};
};

int main() {
    mcp::Server server{"module-test", "1"};
    server.add_tool<Input>("double", "Double an integer",
        [](const Input& input) { return 2 * input.value; });
    const auto json = mcp::encode(Input{21});
    return mcp::decode<Input>(json).value == 21 ? 0 : 1;
}
