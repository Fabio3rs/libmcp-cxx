#if __has_include(<expected>)
#include <expected>
#endif
#include <array>
#include <optional>
#include <sstream>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

#include "indexed_provider.hpp"

import mcp;

mcp::Server make_header_server();

struct Input {
    int value;
    mcp::presence<int> adjustment;
};

template <> struct mcp::reflect<Input> {
    inline static const auto fields = std::tuple{
        mcp::field<&Input::value>("value").minimum(1).maximum(21),
        mcp::field<&Input::adjustment>("adjustment").output_only(),
    };
};

static_assert(mcp::field_count_v<const Input &> == 2);
static_assert(mcp::find_field_index<Input, &Input::value>() == 0);
static_assert(mcp::type_list_contains_v<mcp::field_list_t<Input>,
                                        mcp::field_t<Input, 0>>);

struct UnsupportedMember {};
struct UnsupportedModuleInput {
    UnsupportedMember member;
};

template <> struct mcp::reflect<UnsupportedModuleInput> {
    inline static const auto fields =
        std::tuple{mcp::field<&UnsupportedModuleInput::member>("member")};
};

static_assert(!mcp::ToolInput<UnsupportedModuleInput>);
static_assert(!mcp::ToolOutput<UnsupportedModuleInput>);

struct NoArguments {
    using Input = void;
    using Output = int;
    using Error = void;

    static constexpr auto name = "z_counter";
    static constexpr auto description = "Register a reusable contract";
};
static_assert(mcp::ToolContract<NoArguments>);
static_assert(mcp::ToolInput<NoArguments::Input> &&
              mcp::ToolOutput<NoArguments::Output>);

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
enum class Failure { unavailable };
template <> struct mcp::tool_error_traits<Failure> {
    static const char *message(Failure) { return "Unavailable"; }
};
struct ExpectedTool : NoArguments {
    using Error = Failure;
    static constexpr auto name = "z_expected";
    std::expected<int, Error> operator()() const {
        return std::unexpected(Error::unavailable);
    }
};
static_assert(mcp::expected_traits<std::expected<int, Failure>>::value);
static_assert(mcp::ToolContract<ExpectedTool>);
#endif

struct IntegerWriter {
    int written = 0;
    void write_integer(int value) { written = value; }
};

static_assert(mcp::Encodable<int, IntegerWriter>);
static_assert(mcp::container_traits<const std::array<int, 2> &>::kind ==
              mcp::ContainerKind::fixed_sequence);
static_assert(mcp::container_traits<const std::array<int, 2> &>::extent == 2);

struct StrongInteger {
    int value;
};

template <> struct mcp::codec<StrongInteger> {
    static mcp::Schema make_schema(mcp::SchemaDirection) {
        return mcp::Schema{mcp::NumberSchema{true}};
    }

    template <class Reader>
        requires mcp::Decodable<int, Reader>
    static StrongInteger decode(Reader &reader) {
        return {mcp::read_value<int>(reader)};
    }

    template <class Writer>
        requires mcp::Encodable<int, Writer>
    static void encode(Writer &writer, const StrongInteger &number) {
        mcp::write_value(writer, number.value);
    }
};

enum class Mode { compact };
using Option = std::variant<int, Mode>;

template <> struct mcp::enum_traits<Mode> {
    inline static constexpr std::array values{
        mcp::enum_entry{Mode::compact, "compact"}};
};

template <> struct mcp::variant_tags<Option> {
    inline static constexpr std::array<std::string_view, 2> names{"number",
                                                                  "mode"};
};

struct Constructed {
    const int value;
    explicit Constructed(int number) : value(number) {}
};

template <> struct mcp::reflect<Constructed> {
    inline static const auto fields =
        std::tuple{mcp::field<&Constructed::value>("value")};
    static Constructed construct(int number) { return Constructed(number); }
};

template <> struct mcp::reflect<reflection_test::Child> {
    inline static const auto fields = mcp::indexed_fields<
        reflection_test::TupleProvider<reflection_test::Child>>();
};

static_assert(mcp::Reflected<reflection_test::Child>);

int main() {
    const auto model = mcp::schema_model<Constructed>();
    if (!std::holds_alternative<mcp::ObjectSchema>(model.root.node) ||
        mcp::schema_json(model).at("type") != "object") {
        return 1;
    }
    reflection_test::Child child{{7}};
    mcp::get_field<0>(child) = 8;
    if (mcp::get_field<0>(
            mcp::decode<reflection_test::Child>(mcp::encode(child))) != 8) {
        return 1;
    }
    if (mcp::decode<Constructed>(mcp::encode(Constructed(19))).value != 19) {
        return 1;
    }
    IntegerWriter writer;
    mcp::write_value(writer, 21);
    if (writer.written != 21) {
        return 1;
    }
    const StrongInteger strong{42};
    if (mcp::decode<StrongInteger>(mcp::encode(strong)).value != 42 ||
        mcp::encode_json_text(strong) != "42" ||
        mcp::schema<StrongInteger>().at("type") != "integer") {
        return 1;
    }
    using UntaggedOption = mcp::untagged_variant<int, Mode>;
    const auto untagged =
        mcp::decode<UntaggedOption>(mcp::encode(UntaggedOption{Mode::compact}));
    if (std::get<Mode>(untagged.value) != Mode::compact) {
        return 1;
    }
    const Option option = Mode::compact;
    if (mcp::decode<Option>(mcp::encode(option)) != option) {
        return 1;
    }
    const auto tuple = std::tuple{1, false};
    if (mcp::decode<decltype(tuple)>(mcp::encode(tuple)) != tuple) {
        return 1;
    }
    const auto sequence = mcp::encode(std::array<int, 2>{1, 2});
    if (mcp::decode<std::array<int, 2>>(sequence) != std::array<int, 2>{1, 2}) {
        return 1;
    }
    const auto resource = mcp::ToolResult::from_content({
        mcp::EmbeddedResource{
            mcp::TextResourceContents{"example://module", "test"}},
    });
    if (resource.json().at("content").at(0).at("resource").at("text") !=
        "test") {
        return 1;
    }
    auto header_server = make_header_server();
    std::istringstream requests(R"({"jsonrpc":"2.0","id":7,"method":"ping"})");
    std::ostringstream replies;
    if (mcp::run_stdio(header_server, requests, replies) != 0 ||
        mcp::parse_message(replies.str()).at("id") != 7) {
        return 1;
    }
    std::istringstream empty;
    mcp::Client client(mcp::stdio_client_transport(empty, replies));
    mcp::Server server{"module-test", "1"};
    server.prompt(
        "review", "Review source", mcp::args("code"),
        [](std::string code) { return mcp::user_message(std::move(code)); });
    server.add_tool<Input>("project",
                           "Project the input onto the output contract",
                           [](Input input) { return input; });
    server.add_tool<NoArguments>([] { return 1; });
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
    server.add_tool(ExpectedTool{});
#endif
    mcp::ToolGroup group;
    group.add(mcp::make_tool("z_sum", mcp::args("a", "b"), [](int a, int b) {
                  return a + b;
              }).read_only());
    server.add_tools(std::move(group));
    const auto input = mcp::schema<Input>(mcp::SchemaDirection::Input);
    const auto output = mcp::schema<Input>(mcp::SchemaDirection::Output);
    if (input.at("properties").contains("adjustment") ||
        !output.at("properties").contains("adjustment")) {
        return 1;
    }
    const auto advertised = server.list_tools().at("tools").at(0);
    if (advertised.at("inputSchema") != input ||
        advertised.at("outputSchema") != output) {
        return 1;
    }
    if (mcp::parse_message(mcp::encode_json_text(Input{21})) !=
        mcp::encode(Input{21})) {
        return 1;
    }
    const auto json = mcp::encode(Input{21});
    const auto decoded = mcp::decode<Input>(json);
    return mcp::get_field<0>(decoded) == 21 && decoded.adjustment.is_missing()
               ? 0
               : 1;
}
