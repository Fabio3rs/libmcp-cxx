#include <mcp/arguments.hpp>
#include <mcp/client.hpp>
#include <mcp/configuration.hpp>
#include <mcp/json_text.hpp>
#include <mcp/server.hpp>

#include "indexed_provider.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace {

struct ConsumerConfiguration {
    int setting = 1;
};

struct MoveOnlySetting {
    std::unique_ptr<int> value;
    void operator()(ConsumerConfiguration &configuration) && {
        configuration.setting = *std::move(value);
    }
};

constexpr auto append_digit(int digit) {
    return [digit](ConsumerConfiguration &configuration) {
        configuration.setting = configuration.setting * 10 + digit;
    };
}

static_assert(mcp::ConfigurationModifier<MoveOnlySetting, ConsumerConfiguration>);
static_assert(!mcp::ConfigurationModifier<MoveOnlySetting &, ConsumerConfiguration>);
static_assert(!mcp::ConfigurationModifier<
              decltype([](ConsumerConfiguration &) { return 0; }), ConsumerConfiguration>);
static_assert(mcp::compose_configuration<ConsumerConfiguration>().setting == 1);
static_assert(mcp::compose_configuration<ConsumerConfiguration>(
                  append_digit(2), append_digit(3)).setting == 123);

template <class Client>
concept CanBindTool = requires(Client &&client) {
    std::forward<Client>(client).template bind<void, std::int32_t>("example");
};

static_assert(CanBindTool<mcp::Client &>);
static_assert(!CanBindTool<mcp::Client>);

struct UnsupportedToolValue {};

template <class Input, class Callback>
concept CanRegisterTypedTool =
    requires(mcp::Server &server, Callback callback) {
        server.template add_tool<Input>("example", "", callback);
    };

template <class Callback>
concept CanRegisterInferredTool =
    requires(mcp::Server &server, Callback callback) {
        server.tool("example", mcp::args("value"), callback);
    };

static_assert(mcp::ToolInput<int> && mcp::ToolOutput<int>);
static_assert(mcp::ToolInput<void> && mcp::ToolOutput<void>);
static_assert(!mcp::ToolInput<UnsupportedToolValue> &&
              !mcp::ToolOutput<UnsupportedToolValue>);
static_assert(mcp::ToolOutput<mcp::ToolResult>);
static_assert(mcp::container_traits<int>::kind == mcp::ContainerKind::none);
static_assert(mcp::container_traits<const std::vector<bool> &>::kind ==
              mcp::ContainerKind::sequence);
static_assert(
    std::same_as<mcp::container_traits<const std::vector<bool> &>::element_type,
                 bool>);
static_assert(mcp::container_traits<std::array<int, 0>>::extent == 0);
static_assert(mcp::container_traits<std::tuple<>>::extent == 0);
static_assert(
    std::same_as<
        mcp::container_traits<std::pair<int, const bool &>>::element_types,
        std::tuple<int, const bool &>>);
static_assert(
    std::same_as<mcp::container_traits<std::map<std::string, int>>::mapped_type,
                 int>);
static_assert(
    std::same_as<mcp::container_traits<std::unordered_map<int, bool>>::key_type,
                 int>);
static_assert(CanRegisterTypedTool<int, int (*)(int)>);
static_assert(
    !CanRegisterTypedTool<UnsupportedToolValue, int (*)(UnsupportedToolValue)>);
static_assert(!CanRegisterTypedTool<int, UnsupportedToolValue (*)(int)>);
static_assert(!CanRegisterInferredTool<UnsupportedToolValue (*)(int)>);

int checks = 0;

void check(bool condition, const std::string &message) {
    ++checks;
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Exception = mcp::ValidationError, class Fn>
void rejects(Fn &&fn, std::string_view expected = {}) {
    ++checks;
    try {
        fn();
    } catch (const Exception &error) {
        if (!expected.empty() &&
            std::string_view(error.what()).find(expected) ==
                std::string_view::npos) {
            throw std::runtime_error(std::string("unexpected error: ") +
                                     error.what());
        }
        return;
    }
    throw std::runtime_error("expected rejection");
}

struct NumericId {
    explicit NumericId(int initial) : value(initial) {}
    int value;
};

struct IntegerChannel {
    int value = 0;

    template <std::same_as<int> T> T read_integer() const { return value; }

    void write_integer(int next) { value = next; }
};

struct ArrayReader {
    std::span<const std::optional<int>> elements;
    std::optional<int> scalar;

    std::size_t position = 0;

    std::optional<std::size_t> begin_array() {
        position = 0;
        return std::nullopt; // Model a stream that does not know its length
                             // upfront.
    }
    std::optional<ArrayReader> next_element() {
        if (position == elements.size()) {
            return std::nullopt;
        }
        return ArrayReader{{}, elements[position++]};
    }
    bool try_read_null() const { return !scalar.has_value(); }
    std::runtime_error error(std::string message) const {
        return std::runtime_error(std::move(message));
    }

    template <std::same_as<int> T> T read_integer() const {
        return scalar.value();
    }
};

struct ArrayWriter {
    std::vector<std::optional<int>> &output;
    std::optional<std::size_t> index;

    void begin_array(std::size_t size) {
        output.clear();
        output.reserve(size);
    }

    ArrayWriter append_element() {
        output.emplace_back();
        return {output, output.size() - 1};
    }

    void end_array() {}
    void write_null() { output.at(index.value()).reset(); }
    void write_integer(int value) { output.at(index.value()) = value; }
};

using Entries = std::vector<std::pair<std::string, std::optional<int>>>;

struct ObjectReader {
    std::span<const Entries::value_type> entries;
    std::optional<int> scalar;
    std::string location = "$";
    std::size_t position = 0;

    void begin_object() { position = 0; }
    std::optional<std::pair<std::string_view, ObjectReader>> next_member() {
        if (position == entries.size()) {
            return std::nullopt;
        }
        const auto &[name, value] = entries[position++];
        return std::pair{std::string_view(name),
                         ObjectReader{{}, value, property_path(name)}};
    }
    const std::string &path() const { return location; }
    std::string property_path(std::string_view name) const {
        return location + "." + std::string(name);
    }
    bool try_read_null() const { return !scalar.has_value(); }

    template <std::same_as<int> T> T read_integer() const {
        return scalar.value();
    }
};

struct ObjectWriter {
    Entries &entries;
    std::string location = "$";
    std::optional<std::size_t> slot;

    void begin_object() { entries.clear(); }
    ObjectWriter member(std::string_view name) {
        entries.emplace_back(std::string(name), std::nullopt);
        return {entries, property_path(name), entries.size() - 1};
    }
    void end_object() {}
    const std::string &path() const { return location; }
    std::string property_path(std::string_view name) const {
        return location + "." + std::string(name);
    }
    void write_null() { entries.at(slot.value()).second.reset(); }
    bool is_null() const {
        return !entries.at(slot.value()).second.has_value();
    }
    void write_integer(int value) { entries.at(slot.value()).second = value; }
};

struct RecordIo {
    int count;
    std::optional<int> limit;
    int input_only;
    int output_only = 9;
};

enum class Mode { fast, reliable };
enum class Unmapped { value };
enum class InvalidNames { one, two };
using Choice = std::variant<int, int, Mode, std::monostate>;
using UntaggedChoice = mcp::untagged_variant<int, std::string>;
using OverlappingChoice = mcp::untagged_variant<int, double>;
using FloatingChoice = mcp::untagged_variant<float, double>;
using Token = std::variant<std::monostate, std::string, int>;

struct TokenReader {
    std::span<const Token> input;
    const Token *token = nullptr;
    std::size_t position = 0;

    std::optional<std::size_t> begin_array() {
        position = 0;
        return std::nullopt;
    }
    std::optional<TokenReader> next_element() {
        if (position == input.size()) {
            return std::nullopt;
        }
        return TokenReader{{}, &input[position++]};
    }
    std::runtime_error error(std::string message) const {
        return std::runtime_error(std::move(message));
    }
    bool try_read_null() const {
        return std::holds_alternative<std::monostate>(*token);
    }
    std::string read_string() const { return std::get<std::string>(*token); }

    template <std::same_as<int> T> T read_integer() const {
        return std::get<int>(*token);
    }
};

struct TokenWriter {
    std::vector<Token> &output;
    std::size_t index = 0;

    void begin_array(std::size_t size) {
        output.clear();
        output.reserve(size);
    }
    TokenWriter append_element() {
        output.emplace_back();
        return {output, output.size() - 1};
    }
    void end_array() {}
    void write_null() { output.at(index) = std::monostate{}; }
    void write_string(std::string_view value) {
        output.at(index) = std::string(value);
    }
    void write_integer(int value) { output.at(index) = value; }
};

struct ImmutableRange {
    const int start;
    const int stop;
    const int width;

    explicit ImmutableRange(int first, int last)
        : start(first), stop(last), width(last - first) {}
};

struct ReadOnlyWithoutFactory {
    const int value = 1;
};

struct MoveOnlyNumber {
    explicit MoveOnlyNumber(int number)
        : value(std::make_unique<int>(number)) {}
    std::unique_ptr<int> value;
};

struct OwnedRecord {
    MoveOnlyNumber id;
    explicit OwnedRecord(MoveOnlyNumber number) : id(std::move(number)) {}
};

using IndexedChild = reflection_test::Child;
using IndexedRecord = reflection_test::Record;
using ChildProvider = reflection_test::TupleProvider<IndexedChild>;
using RecordProvider = reflection_test::TupleProvider<IndexedRecord>;

struct ComputedLength {
    using model_type = IndexedRecord;
    using value_type = std::size_t;

    static std::size_t get(const IndexedRecord &record) noexcept {
        return RecordProvider::get<0>(record).size();
    }
};

struct UnregisteredRecord {
    std::tuple<int> data;
    static constexpr std::array<std::string_view, 1> names{"number"};
};

struct UnsupportedCodec {};

struct HiddenValue {
    std::unique_ptr<int> secret = std::make_unique<int>(73);
};

struct Patch {
    mcp::presence<std::string> label;
    mcp::presence<int> limit;
    mcp::presence<int> required;
};

struct Bounded {
    std::string text;
    std::optional<int> count;
};

struct Projected {
    std::string input;
    std::string output = "initial";
    int count = 0;
    std::unique_ptr<int> private_data = std::make_unique<int>(7);
};

struct EmptyModel {};
struct InvalidModel {};
struct WrongOwner {};

struct Address {
    std::string city;
};

struct Search {
    std::string query;
    std::optional<int> limit;
    bool case_sensitive = true;
    std::optional<std::string> tag;
    Address address;
    HiddenValue internal;
};

struct NullDefault {
    std::optional<int> value = 9;
};

struct OptionalDefault {
    std::optional<int> value;
};

struct Port {
    std::uint16_t value;
};

struct Recursive {
    std::vector<Recursive> children;
};

struct UnsupportedRecord {
    std::vector<UnsupportedRecord> children;
    UnsupportedToolValue payload;
};

struct DirectionalRecord {
    int value;
    UnsupportedToolValue response_only;
};

struct Forest {
    Recursive primary;
    Recursive secondary;
};

struct SchemaCollision {};
struct NativeSchemaOnly {};
struct LegacySchemaOnly {};

struct RecursiveSecond;
struct RecursiveFirst {
    std::vector<RecursiveSecond> children;
};
struct RecursiveSecond {
    std::vector<RecursiveFirst> parents;
};

} // namespace

template <> struct mcp::enum_traits<Mode> {
    inline static constexpr std::array values{
        mcp::enum_entry{Mode::fast, "fast"},
        mcp::enum_entry{Mode::reliable, "reliable"},
    };
};

template <> struct mcp::enum_traits<InvalidNames> {
    inline static constexpr std::array values{
        mcp::enum_entry{InvalidNames::one, "same"},
        mcp::enum_entry{InvalidNames::two, "same"},
    };
};

template <> struct mcp::variant_tags<Choice> {
    inline static constexpr std::array<std::string_view, 4> names{
        "left", "right", "mode", "empty"};
};

static_assert(mcp::variant_traits<const Choice &>::size == 4);
static_assert(mcp::variant_traits<UntaggedChoice>::size == 2);
static_assert(!mcp::Decodable<UntaggedChoice, TokenReader>);
static_assert(
    std::same_as<mcp::variant_traits<Choice>::alternative_type<2>, Mode>);
static_assert(!mcp::SchemaProvider<Unmapped>);
static_assert(!mcp::SchemaProvider<std::variant<int, std::string>>);
static_assert(!mcp::detail::valid_enum_names<InvalidNames>());
static_assert(mcp::Decodable<Choice, TokenReader>);
static_assert(mcp::Encodable<Choice, TokenWriter>);

template <> struct mcp::codec<NumericId> {
    static mcp::Json schema() { return mcp::schema<int>(); }

    template <class Reader>
        requires mcp::Decodable<int, Reader>
    static NumericId decode(Reader &reader) {
        return NumericId(mcp::read_value<int>(reader));
    }

    template <class Writer>
        requires mcp::Encodable<int, Writer>
    static void encode(Writer &writer, const NumericId &id) {
        mcp::write_value(writer, id.value);
    }
};

static_assert(mcp::Decodable<int, IntegerChannel>);
static_assert(mcp::Encodable<NumericId, IntegerChannel>);
static_assert(!mcp::Decodable<bool, IntegerChannel>);
static_assert(!mcp::Decodable<double, IntegerChannel>);
static_assert(!mcp::Decodable<UnsupportedCodec, IntegerChannel>);
static_assert(!mcp::Encodable<UnsupportedCodec, IntegerChannel>);
static_assert(!mcp::SchemaProvider<UnsupportedCodec>);
static_assert(mcp::Decodable<std::vector<std::optional<int>>, ArrayReader>);
static_assert(mcp::Encodable<std::array<std::optional<int>, 2>, ArrayWriter>);
static_assert(!mcp::Decodable<std::vector<int>, IntegerChannel>);
static_assert(!mcp::Decodable<std::vector<double>, ArrayReader>);
static_assert(!mcp::SchemaProvider<std::vector<UnsupportedCodec>>);

template <> struct mcp::reflect<IndexedChild> {
    inline static const auto fields = mcp::indexed_fields<ChildProvider>();
};

template <> struct mcp::reflect<IndexedRecord> {
    inline static const auto fields = std::tuple{
        mcp::indexed_field<RecordProvider, 0>("display_name")
            .alias("name")
            .min_length(1),
        mcp::indexed_field<RecordProvider, 1>(),
        mcp::indexed_field<RecordProvider, 2>().default_value(false),
        mcp::accessed_field<ComputedLength>("length").output_only(),
    };
};

static_assert(mcp::IndexedReflectionProvider<
              reflection_test::TupleProvider<UnregisteredRecord>>);
static_assert(!mcp::Reflected<UnregisteredRecord>);
static_assert(mcp::Reflected<IndexedRecord> &&
              mcp::FieldAccessor<ComputedLength>);
static_assert(std::is_empty_v<mcp::indexed_accessor<RecordProvider, 0>>);
static_assert(std::same_as<mcp::field_t<IndexedRecord, 0>::accessor_type,
                           mcp::indexed_accessor<RecordProvider, 0>>);
static_assert(
    std::same_as<decltype(mcp::get_field<0>(std::declval<IndexedRecord &>())),
                 std::string &>);
static_assert(std::same_as<decltype(mcp::get_field<0>(
                               std::declval<const IndexedRecord &>())),
                           const std::string &>);
static_assert(
    std::same_as<decltype(mcp::get_field<0>(std::declval<IndexedRecord &&>())),
                 std::string &&>);
static_assert(noexcept(mcp::get_field<0>(std::declval<IndexedRecord &>())));
constexpr auto missing_indexed_member =
    mcp::find_field_index<IndexedRecord, &IndexedRecord::data>();
static_assert(!missing_indexed_member.has_value());

template <> struct mcp::reflect<ImmutableRange> {
    inline static const auto fields = std::tuple{
        mcp::field<&ImmutableRange::width>("width").output_only(),
        mcp::field<&ImmutableRange::start>("start").alias("first").minimum(0),
        mcp::field<&ImmutableRange::stop>("stop").minimum(0).default_value(12),
    };
    inline static int constructions = 0;

    static ImmutableRange construct(int start, int stop) {
        if (start > stop) {
            throw mcp::ValidationError("start must not exceed stop");
        }
        ++constructions;
        return ImmutableRange(start, stop);
    }
    static ImmutableRange construct_output(int width, int start, int stop) {
        auto range = ImmutableRange(start, stop);
        if (width != range.width) {
            throw mcp::ValidationError("inconsistent width");
        }
        return range;
    }
};

template <> struct mcp::reflect<ReadOnlyWithoutFactory> {
    inline static const auto fields =
        std::tuple{mcp::field<&ReadOnlyWithoutFactory::value>("value")};
};

template <> struct mcp::codec<MoveOnlyNumber> {
    static mcp::Json schema() { return mcp::schema<int>(); }

    template <class Reader>
        requires mcp::Decodable<int, Reader>
    static MoveOnlyNumber decode(Reader &reader) {
        return MoveOnlyNumber(mcp::read_value<int>(reader));
    }

    template <class Writer>
        requires mcp::Encodable<int, Writer>
    static void encode(Writer &writer, const MoveOnlyNumber &number) {
        mcp::write_value(writer, *number.value);
    }
};

template <> struct mcp::reflect<OwnedRecord> {
    inline static const auto fields =
        std::tuple{mcp::field<&OwnedRecord::id>("id")};
    static OwnedRecord construct(MoveOnlyNumber id) {
        return OwnedRecord(std::move(id));
    }
};

static_assert(!std::default_initializable<ImmutableRange>);
static_assert(mcp::Decodable<ImmutableRange, ObjectReader>);
static_assert(mcp::Decodable<OwnedRecord, ObjectReader>);
static_assert(!mcp::Decodable<ReadOnlyWithoutFactory, ObjectReader>);
static_assert(mcp::Encodable<ReadOnlyWithoutFactory, ObjectWriter>);

template <class Input, class Output>
concept CanBindToolTypes = requires(mcp::Client &client) {
    client.template bind<Input, Output>("example");
};

template <class Args, class Result> struct ClientContract {
    using Input = Args;
    using Output = Result;
    using Error = void;
    static constexpr auto name = "example";
    static constexpr auto description = "Client-only contract test";
};

template <class Contract>
concept CanCallToolContract =
    requires(mcp::Client &client, const typename Contract::Input &args) {
        client.template call<Contract>(args);
    };

static_assert(CanBindToolTypes<ReadOnlyWithoutFactory, int>);
static_assert(!CanBindToolTypes<int, std::vector<ReadOnlyWithoutFactory>>);
static_assert(CanCallToolContract<ClientContract<ReadOnlyWithoutFactory, int>>);
static_assert(!CanCallToolContract<
              ClientContract<int, std::vector<ReadOnlyWithoutFactory>>>);

template <> struct mcp::reflect<RecordIo> {
    inline static const auto fields = std::tuple{
        mcp::field<&RecordIo::count>("count")
            .alias("n")
            .minimum(1)
            .default_value(2),
        mcp::field<&RecordIo::limit>("limit").omittable(),
        mcp::field<&RecordIo::input_only>("input").input_only(),
        mcp::field<&RecordIo::output_only>("output").output_only(),
    };
};

static_assert(mcp::Decodable<RecordIo, ObjectReader>);
static_assert(mcp::Encodable<RecordIo, ObjectWriter>);
static_assert(!mcp::Decodable<RecordIo, IntegerChannel>);

template <> struct mcp::reflect<Address> {
    inline static const auto fields =
        std::tuple{mcp::field<&Address::city>("city")};
};

template <> struct mcp::reflect<Search> {
    inline static const auto fields =
        std::tuple{mcp::field<&Search::query>("query", "Search text"),
                   mcp::field<&Search::limit>("limit"),
                   mcp::field<&Search::case_sensitive>("case_sensitive")
                       .default_value(false),
                   mcp::field<&Search::tag>("tag").omittable(),
                   mcp::field<&Search::address>("address")};
};

template <> struct mcp::reflect<Patch> {
    inline static const auto fields = std::tuple{
        mcp::field<&Patch::label>("label").min_length(1),
        mcp::field<&Patch::limit>("limit").minimum(1).default_value(
            mcp::presence<int>(std::in_place, 2)),
        mcp::field<&Patch::required>("required").require_presence(),
    };
};

static_assert(mcp::presence<int>{}.is_missing());
static_assert(mcp::presence<int>{nullptr}.is_null());
static_assert(mcp::presence<int>{std::in_place, 0}.has_value());

template <> struct mcp::reflect<Bounded> {
    inline static const auto fields = std::tuple{
        mcp::field<&Bounded::text>("text").min_length(1).max_length(2),
        mcp::field<&Bounded::count>("count")
            .minimum(1)
            .maximum(3)
            .default_value(2),
    };
};

template <> struct mcp::reflect<Projected> {
    inline static const auto fields = std::tuple{
        mcp::field<&Projected::input>("label").input_only().min_length(1),
        mcp::field<&Projected::output>("label").output_only(),
        mcp::field<&Projected::count>("count").default_value(2).alias("n"),
        mcp::field<&Projected::private_data>("secret").ignored(),
    };
};

template <> struct mcp::reflect<EmptyModel> {
    inline static constexpr auto fields = std::tuple{};
};

template <> struct mcp::reflect<InvalidModel> {
    inline static constexpr int fields = 0;
};

template <> struct mcp::reflect<WrongOwner> {
    inline static const auto fields = mcp::describe<Address>();
};

template <class T, std::size_t I>
concept HasField = requires { typename mcp::field_t<T, I>; };

static_assert(mcp::Reflected<const Search &>);
static_assert(HasField<Search, 0>);
static_assert(!HasField<Search, 5>);
static_assert(!HasField<WrongOwner, 0>);
static_assert(!mcp::Reflected<int>);
static_assert(!mcp::Reflected<InvalidModel>);
static_assert(!mcp::Reflected<WrongOwner>);
static_assert(mcp::field_count_v<EmptyModel> == 0);
static_assert(mcp::field_count_v<Search> == 5);
static_assert(std::same_as<mcp::field_value_t<const Search &, 0>, std::string>);
static_assert(mcp::type_list_contains_v<mcp::field_list_t<Search>,
                                        mcp::field_t<Search, 4>>);
static_assert(!mcp::type_list_contains_v<mcp::field_list_t<Search>, int>);
constexpr auto address_field_index =
    mcp::find_field_index<Search, &Search::address>();
constexpr auto internal_field_index =
    mcp::find_field_index<Search, &Search::internal>();
constexpr auto foreign_field_index =
    mcp::find_field_index<Search, &Address::city>();
static_assert(address_field_index == 4);
static_assert(!internal_field_index.has_value());
static_assert(!foreign_field_index.has_value());
static_assert(
    std::same_as<decltype(mcp::get_field<0>(std::declval<Search &>())),
                 std::string &>);
static_assert(
    std::same_as<decltype(mcp::get_field<0>(std::declval<const Search &>())),
                 const std::string &>);
static_assert(
    std::same_as<decltype(mcp::get_field<0>(std::declval<Search &&>())),
                 std::string &&>);

template <> struct mcp::reflect<NullDefault> {
    inline static const auto fields = std::tuple{
        mcp::field<&NullDefault::value>("value").default_value(std::nullopt)};
};

template <> struct mcp::reflect<OptionalDefault> {
    inline static const auto fields =
        std::tuple{mcp::field<&OptionalDefault::value>("value")
                       .default_value(7)
                       .omittable()};
};

template <> struct mcp::reflect<Recursive> {
    inline static const auto fields =
        std::tuple{mcp::field<&Recursive::children>("children")};
};

template <> struct mcp::reflect<UnsupportedRecord> {
    inline static const auto fields = std::tuple{
        mcp::field<&UnsupportedRecord::children>("children"),
        mcp::field<&UnsupportedRecord::payload>("payload"),
    };
};

template <> struct mcp::reflect<DirectionalRecord> {
    inline static const auto fields = std::tuple{
        mcp::field<&DirectionalRecord::value>("value"),
        mcp::field<&DirectionalRecord::response_only>("responseOnly")
            .output_only(),
    };
};

static_assert(mcp::ToolInput<Recursive> && mcp::ToolOutput<Recursive>);
static_assert(!mcp::ToolInput<UnsupportedRecord> &&
              !mcp::ToolOutput<UnsupportedRecord>);
static_assert(!mcp::ToolInput<std::vector<std::optional<UnsupportedRecord>>>);
static_assert(!mcp::ToolOutput<std::map<std::string, UnsupportedRecord>>);
static_assert(mcp::ToolInput<DirectionalRecord> &&
              !mcp::ToolOutput<DirectionalRecord>);
static_assert(
    !CanRegisterTypedTool<UnsupportedRecord, int (*)(UnsupportedRecord)>);

template <> struct mcp::reflect<Forest> {
    inline static const auto fields = std::tuple{
        mcp::field<&Forest::primary>("primary"),
        mcp::field<&Forest::secondary>("secondary"),
    };
};

template <> struct mcp::reflect<RecursiveFirst> {
    inline static const auto fields =
        std::tuple{mcp::field<&RecursiveFirst::children>("children")};
};

template <> struct mcp::reflect<RecursiveSecond> {
    inline static const auto fields =
        std::tuple{mcp::field<&RecursiveSecond::parents>("parents")};
};

template <> struct mcp::codec<NativeSchemaOnly> {
    static mcp::Schema make_schema(mcp::SchemaDirection direction) {
        mcp::Schema result{mcp::StringSchema{{"typed"}}};
        result.description =
            direction == mcp::SchemaDirection::Input ? "Input" : "Output";
        return result;
    }
};

template <> struct mcp::codec<LegacySchemaOnly> {
    static mcp::Json schema() {
        return {{"type", "string"}, {"x-extension", mcp::Json::array({1, 2})}};
    }
};

template <> struct mcp::codec<SchemaCollision> {
    static mcp::Json schema() {
        return {{"type", "object"},
                {"properties", {{"node", mcp::schema<Recursive>()}}},
                {"$defs", {{"mcp_type_0", {{"type", "string"}}}}}};
    }
};

template <> struct mcp::codec<Port> {
    static mcp::Json schema() {
        return {{"type", "integer"}, {"minimum", 1}, {"maximum", 65535}};
    }
    static Port decode(const mcp::Json &value, std::string path) {
        const auto number = mcp::decode<std::uint16_t>(value, path);
        if (number == 0) {
            throw mcp::ValidationError(std::move(path), "port must be nonzero");
        }
        return {number};
    }
    static mcp::Json encode(Port value) {
        if (value.value == 0) {
            throw mcp::ValidationError("$", "port must be nonzero");
        }
        return mcp::encode(value.value);
    }
};

static void test_json_text_writer() {
    const auto equivalent = [](const auto &value) {
        return mcp::parse_message(mcp::encode_json_text(value)) ==
               mcp::encode(value);
    };
    check(
        equivalent(std::tuple{std::numeric_limits<std::int64_t>::min(),
                              std::numeric_limits<std::uint64_t>::max(), true}),
        "text writer integral limits");
    std::string escaped = "é😀\t\n\r\b\f\"\\";
    escaped += '\0';
    escaped += '\x1f';
    check(equivalent(std::unordered_map<std::string, std::string>{
              {escaped, escaped}, {"z", "a"}}),
          "text writer escapes keys and values");
    const auto mixed_utf8 =
        std::string(65, 'a') + escaped + std::string(33, 'z');
    check(mcp::encode_input(std::vector<std::string>{mixed_utf8}) ==
              mcp::Json::array({mixed_utf8}),
          "input writer preserves UTF-8 and control characters across ASCII "
          "runs");
    check(equivalent(std::vector<std::optional<Port>>{Port{443}, std::nullopt}),
          "text writer falls back to legacy codecs inside arrays");
    for (const double value :
         {-0.0, 1.0, 0.1, 1e30, std::numeric_limits<double>::denorm_min(),
          std::numeric_limits<double>::max()}) {
        const auto written = mcp::parse_message(mcp::encode_json_text(value));
        check(written.is_number_float() && written.get<double>() == value &&
                  std::signbit(written.get<double>()) == std::signbit(value),
              "text writer preserves floating-point value and sign");
    }
    for (const std::string invalid :
         {"\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe2\x82"}) {
        bool rejected = false;
        try {
            (void)mcp::encode_json_text(std::vector<std::string>{invalid});
        } catch (const mcp::ValidationError &error) {
            rejected = std::string_view(error.what()).starts_with("$[0]:");
        }
        check(rejected, "text writer rejects malformed UTF-8 with path");
        rejected = false;
        try {
            (void)mcp::encode_input(
                std::vector<std::string>{std::string(65, 'a') + invalid});
        } catch (const mcp::ValidationError &error) {
            rejected = std::string_view(error.what()).starts_with("$[0]:");
        }
        check(rejected,
              "input writer rejects malformed UTF-8 values before transport");
        rejected = false;
        try {
            (void)mcp::encode_input(std::map<std::string, int>{
                {std::string(65, 'a') + invalid, 42}});
        } catch (const mcp::ValidationError &error) {
            rejected = std::string_view(error.what()).starts_with("$:");
        }
        check(rejected, "input writer reports malformed UTF-8 keys at the "
                        "enclosing object");
    }
    bool rejected = false;
    try {
        (void)mcp::encode_json_text(std::numeric_limits<double>::infinity());
    } catch (const mcp::ValidationError &) {
        rejected = true;
    }
    check(rejected, "text writer rejects non-finite numbers");
}

struct DirectionalContract {
    using Input = RecordIo;
    using Output = std::vector<RecordIo>;
    using Error = void;
    static constexpr auto name = "directional";
    static constexpr auto description = "Exercise directional contracts";
    Output operator()(Input input) const {
        input.output_only = input.input_only * 2;
        return {input};
    }
};

static void test_directional_io() {
    using mcp::Json;
    const RecordIo record{3, {}, 7, 42};
    check(mcp::encode_input(record) == Json{{"count", 3}, {"input", 7}},
          "encode input selects request fields");
    const auto projection = mcp::encode(record);
    const auto rows =
        mcp::decode_output<std::vector<RecordIo>>(Json::array({projection}));
    check(rows[0].count == 3 && rows[0].output_only == 42 && !rows[0].limit &&
              rows[0].input_only == 0,
          "decode output selects response fields recursively");

    for (const auto &wrong :
         {Json{{"n", 3}, {"output", 5}}, Json{{"output", 5}},
          Json{{"count", 0}, {"output", 5}},
          Json{{"count", 3}, {"input", 5}, {"output", 5}}}) {
        bool rejected = false;
        try {
            (void)mcp::decode_output<RecordIo>(wrong);
        } catch (const mcp::ValidationError &) {
            rejected = true;
        }
        check(rejected, "output rejects input aliases/defaults, invalid bounds "
                        "and input-only keys");
    }
    const auto range = mcp::decode_output<ImmutableRange>(
        Json{{"width", 7}, {"start", 1}, {"stop", 8}});
    check(range.width == 7 && range.start == 1,
          "output factory hydrates immutable model");
    bool rejected = false;
    try {
        (void)mcp::decode_output<ImmutableRange>(
            Json{{"width", 6}, {"start", 1}, {"stop", 8}});
    } catch (const mcp::ValidationError &) {
        rejected = true;
    }
    check(rejected, "output factory can reject an inconsistent response");

    mcp::Server server{"directional", "1"};
    server.add_tool(DirectionalContract{});
    mcp::Session session;
    std::optional<Json> pending;
    mcp::Client client({
        [&](const Json &message, std::optional<mcp::ProtocolVersion>) {
            pending = server.dispatch(session, message);
        },
        [&] { return std::exchange(pending, std::nullopt); },
    });
    (void)client.initialize("directional-client", "1");
    const auto result = client.call<DirectionalContract>(record);
    check(result.value[0].output_only == 14 && result.value[0].input_only == 0,
          "typed client respects both projections in the same RPC");
}

int main(int argc, char **argv) {
    const auto directional = mcp::make_tool<DirectionalRecord>(
        "directional", [](DirectionalRecord record) { return record.value; });
    (void)directional;
    try {
        auto configured = mcp::compose_configuration<ConsumerConfiguration>(
            MoveOnlySetting{std::make_unique<int>(4)});
        const auto change = append_digit(5);
        mcp::apply_modifiers(configured, change, append_digit(6));
        check(configured.setting == 456,
              "Public configuration preserves modifier order and value categories");

        test_json_text_writer();
        test_directional_io();
        using mcp::Json;
        {
            const auto native = mcp::schema_model<NativeSchemaOnly>(
                mcp::SchemaDirection::Output);
            check(std::get<mcp::StringSchema>(native.root.node).names ==
                          std::vector<std::string>{"typed"} &&
                      native.root.description == "Output",
                  "custom codecs can provide typed schema directly");
            const auto legacy = mcp::schema_model<LegacySchemaOnly>();
            check(std::holds_alternative<mcp::LegacyJsonSchema>(
                      legacy.root.node) &&
                      mcp::schema_json(legacy)["x-extension"] ==
                          Json::array({1, 2}),
                  "legacy schema escape hatch preserves unknown keywords");
            const auto typed_forest = mcp::schema_model<Forest>();
            const auto &root =
                std::get<mcp::ObjectSchema>(typed_forest.root.node);
            check(root.properties.size() == 2 &&
                      typed_forest.definitions.size() == 1 &&
                      std::get<mcp::ReferenceSchema>(
                          root.properties[1].value->node)
                              .definition == typed_forest.definitions[0].name,
                  "recursive definitions and references remain typed until "
                  "rendering");
            const auto named_model =
                mcp::arguments(mcp::arg<int>("count").minimum(1).alias("n"))
                    .schema_model();
            const auto &property =
                std::get<mcp::ObjectSchema>(named_model.root.node)
                    .properties.at(0);
            check(property.aliases == std::vector<std::string>{"n"} &&
                      std::get<std::int64_t>(*property.value->minimum) == 1,
                  "named arguments expose typed metadata");
        }
        {
            auto indexed = mcp::decode<IndexedRecord>(
                Json{{"name", "demo"}, {"child", {{"number", 4}}}});
            auto &name = mcp::get_field<0>(indexed);
            const auto &read_only = indexed;
            check(&name == &std::get<0>(indexed.data) &&
                      &name == &mcp::get_field<0>(read_only),
                  "index access returns references into the original object");
            name.append("!");
            mcp::get_field<0>(mcp::get_field<1>(indexed)) = 8;
            check(mcp::encode(indexed) == Json{{"display_name", "demo!"},
                                               {"child", {{"number", 8}}},
                                               {"active", false},
                                               {"length", 5}},
                  "indexed nested objects and computed accessor encode");
            rejects(
                [] {
                    (void)mcp::decode<IndexedRecord>(
                        Json{{"name", ""}, {"child", {{"number", 4}}}});
                },
                "minLength");
            const auto input = mcp::schema<IndexedRecord>();
            const auto output =
                mcp::schema<IndexedRecord>(mcp::SchemaDirection::Output);
            check(input["properties"]["display_name"]["minLength"] == 1 &&
                      input["properties"]["child"]["properties"]["number"]
                           ["type"] == "integer" &&
                      !input["properties"].contains("length") &&
                      output["properties"].contains("length"),
                  "provider descriptors share schema generation and policy "
                  "metadata");
            const auto temporary_name =
                mcp::indexed_field<RecordProvider, 0>(std::string("owned"));
            check(temporary_name.name == "owned",
                  "indexed descriptor owns temporary name metadata");
        }
        const auto range = mcp::decode<ImmutableRange>(Json{{"first", 3}});
        check(range.start == 3 && range.stop == 12 && range.width == 9,
              "factory receives input fields only, in declaration order");
        const Entries range_fields{{"stop", 9}, {"start", 2}};
        ObjectReader range_reader{range_fields};
        check(mcp::read_value<ImmutableRange>(range_reader).width == 7,
              "non-default construction works without a JSON backend");
        check(mcp::encode(range) ==
                  Json{{"start", 3}, {"stop", 12}, {"width", 9}},
              "immutable fields encode normally");
        const auto constructed = mcp::reflect<ImmutableRange>::constructions;
        rejects(
            [] {
                (void)mcp::decode<ImmutableRange>(
                    Json{{"start", 1}, {"stop", -1}});
            },
            "minimum");
        rejects(
            [] {
                (void)mcp::decode<ImmutableRange>(
                    Json{{"start", 1}, {"first", 1}});
            },
            "multiple names");
        rejects([] { (void)mcp::decode<ImmutableRange>(Json::object()); },
                "required property");
        rejects(
            [] {
                (void)mcp::decode<ImmutableRange>(
                    Json{{"start", 3}, {"stop", 2}});
            },
            "start must not exceed stop");
        check(mcp::reflect<ImmutableRange>::constructions == constructed,
              "invalid input never constructs the object");
        const auto owned = mcp::decode<OwnedRecord>(Json{{"id", 8}});
        check(*owned.id.value == 8 && mcp::encode(owned) == Json{{"id", 8}},
              "move-only decoded input reaches the factory");
        check(mcp::schema<OwnedRecord>()["properties"]["id"]["type"] ==
                  "integer",
              "move-only fields retain their schema");
        rejects([] { (void)mcp::decode<OwnedRecord>(Json::object()); },
                "required property");
        const auto directional_default = mcp::arguments(
            mcp::arg<RecordIo>("record").default_value(RecordIo{3, {}, 7, 42}));
        if (argc == 2 && std::string_view(argv[1]) == "--codec-schemas") {
            std::cout << Json{
                {"tuple", mcp::schema<std::tuple<int, std::string, std::optional<int>>>()},
                {"pair", mcp::schema<std::pair<int, std::string>>()},
                {"empty_tuple", mcp::schema<std::tuple<>>()},
                {"directional_default", directional_default.schema()},
                {"map", mcp::schema<std::map<std::string, std::optional<int>>>()},
                {"unordered_map", mcp::schema<std::unordered_map<std::string, std::pair<int, int>>>()},
                {"enum", mcp::schema<Mode>()},
                {"variant", mcp::schema<Choice>()},
                {"untagged", mcp::schema<UntaggedChoice>(mcp::SchemaDirection::Output)},
                {"untagged_overlap", mcp::schema<OverlappingChoice>()},
                {"untagged_floating", mcp::schema<FloatingChoice>(mcp::SchemaDirection::Output)},
                {"recursive", mcp::schema<Recursive>()},
                {"mutual", mcp::schema<RecursiveFirst>()},
                {"forest", mcp::schema<Forest>()},
                {"recursive_arguments", mcp::arguments(mcp::arg<Recursive>("root")).schema()},
                {"recursive_result", *mcp::detail::result_contract<std::vector<Recursive>>().schema},
            }.dump() << '\n';
            return 0;
        }

        {
            const auto number = mcp::decode<UntaggedChoice>(Json(17));
            const auto text = mcp::decode<UntaggedChoice>(Json("hello"));
            check(std::get<int>(number.value) == 17 &&
                      mcp::encode(number) == 17,
                  "untagged integer round-trip");
            check(std::get<std::string>(text.value) == "hello" &&
                      mcp::encode(text) == "hello",
                  "untagged string round-trip");
            rejects(
                [] {
                    (void)mcp::decode<UntaggedChoice>(Json(true), "$.choice");
                },
                "$.choice");
            rejects([] { (void)mcp::decode<UntaggedChoice>(Json::object()); },
                    "no matching untagged");
            rejects([] { (void)mcp::decode<OverlappingChoice>(Json(17)); },
                    "ambiguous untagged");
            rejects(
                [] {
                    (void)mcp::decode<mcp::untagged_variant<double, int>>(
                        Json(17));
                },
                "ambiguous untagged");
            const auto decimal = mcp::decode<OverlappingChoice>(Json(1.5));
            check(std::get<double>(decimal.value) == 1.5 &&
                      mcp::encode(decimal) == 1.5,
                  "only one match for fractional numbers");
            rejects([] { (void)mcp::encode(OverlappingChoice{17}); },
                    "ambiguous untagged");
            rejects([] { (void)mcp::encode(OverlappingChoice{17.0}); },
                    "ambiguous untagged");
            const auto tiny = mcp::decode<FloatingChoice>(Json(1e-50));
            check(std::get<double>(tiny.value) == 1e-50 &&
                      mcp::encode(tiny) == 1e-50,
                  "float underflow leaves only the double alternative");
            const auto half_subnormal =
                static_cast<double>(std::numeric_limits<float>::denorm_min()) /
                2;
            const auto nonzero = std::nextafter(
                half_subnormal, std::numeric_limits<double>::infinity());
            check(
                std::get<double>(
                    mcp::decode<FloatingChoice>(Json(half_subnormal)).value) ==
                    half_subnormal,
                "float underflow includes the halfway tie");
            check(mcp::decode<float>(Json(nonzero)) ==
                      std::numeric_limits<float>::denorm_min(),
                  "first accepted wire value rounds to the smallest float");
            rejects([&] { (void)mcp::decode<FloatingChoice>(Json(nonzero)); },
                    "ambiguous untagged");
            rejects([] { (void)mcp::encode(FloatingChoice{0.0}); },
                    "ambiguous untagged");

            using ProjectedChoice = mcp::untagged_variant<Projected, int>;
            const auto projected =
                mcp::decode<ProjectedChoice>(Json{{"label", "request"}});
            check(std::get<Projected>(projected.value).input == "request",
                  "untagged input can use directional fields");
            rejects<std::logic_error>(
                [] {
                    (void)mcp::schema<ProjectedChoice>(
                        mcp::SchemaDirection::Output);
                },
                "identical input and output schemas");
        }
        {
            check(mcp::encode(Mode::fast) == "fast" &&
                      mcp::decode<Mode>(Json("reliable")) == Mode::reliable,
                  "enum round-trips declared strings");
            rejects([] { (void)mcp::decode<Mode>(Json("unknown"), "$.mode"); },
                    "$.mode");
            rejects([] { (void)mcp::decode<Mode>(Json(0)); },
                    "expected string");
            rejects([] { (void)mcp::encode(static_cast<Mode>(9)); },
                    "undeclared enum value");
            const Choice right(std::in_place_index<1>, 42);
            check(mcp::encode(right) == Json::array({"right", 42}),
                  "variant uses its declared alternative tag");
            const auto selected =
                mcp::decode<Choice>(Json::array({"left", 42}));
            check(selected.index() == 0 && std::get<0>(selected) == 42,
                  "tag selects between duplicate types");
            check(mcp::decode<Choice>(Json::array({"right", 42})).index() == 1,
                  "second tag selects second index");
            check(std::get<2>(mcp::decode<Choice>(
                      Json::array({"mode", "fast"}))) == Mode::fast,
                  "nested enum variant payload");
            check(
                mcp::decode<Choice>(Json::array({"empty", nullptr})).index() ==
                    3,
                "monostate payload uses null");
            rejects(
                [] { (void)mcp::decode<Choice>(Json::array({"absent", 1})); },
                "unknown variant tag");
            rejects(
                [] {
                    (void)mcp::decode<Choice>(Json::array({"right", false}),
                                              "$.v");
                },
                "$.v[1]");
            rejects([] { (void)mcp::decode<Choice>(Json::array({"right"})); },
                    "length 2");
            rejects(
                [] { (void)mcp::decode<Choice>(Json::array({"empty", 0})); },
                "expected null");
            check(mcp::schema<Choice>()
                          .at("oneOf")
                          .at(1)
                          .at("prefixItems")
                          .at(0)
                          .at("const") == "right",
                  "variant schema uses the same tag table");
            std::vector<Token> tokens;
            TokenWriter writer{tokens};
            mcp::write_value(writer, right);
            TokenReader reader{tokens};
            check(mcp::read_value<Choice>(reader) == right,
                  "tagged variant round-trips without a JSON backend");
        }
        {
            using Product = std::tuple<int, std::string, std::optional<int>>;
            const Product item{7, "text", std::nullopt};
            check(mcp::encode(item) == Json::array({7, "text", nullptr}),
                  "tuple encodes positionally");
            check(mcp::decode<Product>(mcp::encode(item)) == item,
                  "heterogeneous tuple round-trip");
            check(mcp::encode(std::tuple<>{}) == Json::array(),
                  "empty tuple encodes as an empty array");
            check(mcp::schema<std::tuple<>>().at("items") == false,
                  "empty tuple schema excludes every item");
            rejects(
                [] { (void)mcp::decode<Product>(Json::array({7, "text"})); },
                "length 3");
            rejects(
                [] {
                    (void)mcp::decode<Product>(Json::array({7, false, nullptr}),
                                               "$.t");
                },
                "$.t[1]");
            using Pair = std::pair<NumericId, std::optional<int>>;
            const std::array<std::optional<int>, 2> sequence{42, std::nullopt};
            ArrayReader sequence_reader{sequence};
            const auto product = mcp::read_value<Pair>(sequence_reader);
            check(product.first.value == 42 && !product.second,
                  "pair reads a non-default-constructible value");
            std::vector<std::optional<int>> sequence_output;
            ArrayWriter sequence_writer{sequence_output};
            mcp::write_value(sequence_writer, product);
            check(sequence_output ==
                      std::vector<std::optional<int>>{42, std::nullopt},
                  "pair writes via non-JSON backend");

            using Map = std::map<std::string, std::optional<int>>;
            const Entries wire{{"β", 2}, {"a", std::nullopt}};
            ObjectReader map_reader{wire};
            const Map map = mcp::read_value<Map>(map_reader);
            check(map.at("β") == 2 && !map.at("a"),
                  "map reads arbitrary keys and nullable values");
            Entries map_output;
            ObjectWriter map_writer{map_output};
            mcp::write_value(map_writer, map);
            check(map_output == Entries{{"a", std::nullopt}, {"β", 2}},
                  "map writes through object backend");
            const Entries duplicated{{"a", 1}, {"a", 2}};
            ObjectReader duplicate_reader{duplicated};
            rejects([&] { (void)mcp::read_value<Map>(duplicate_reader); },
                    "duplicate map key");
            rejects([] { (void)mcp::decode<Map>(Json::array()); },
                    "expected object");
            rejects([] { (void)mcp::decode<Map>(Json{{"a", false}}, "$.m"); },
                    R"($.m["a"])");
            for (const auto &key :
                 {std::string{}, std::string("quote\"slash\\"),
                  std::string("line\n\0", 6), std::string("β")}) {
                const auto path = "$.m[" + Json(key).dump() + "]";
                rejects(
                    [&] { (void)mcp::decode<Map>(Json{{key, false}}, "$.m"); },
                    path);
            }
            using Unordered =
                std::unordered_map<std::string, std::pair<int, int>>;
            const Unordered unordered{{"ab", {1, 2}}, {"cd", {3, 4}}};
            check(mcp::decode<Unordered>(mcp::encode(unordered)) == unordered,
                  "unordered_map round-trips nested pairs");
        }
        {
            const auto named =
                mcp::arguments(mcp::arg<NumericId>("id").alias("n"),
                               mcp::arg<mcp::presence<int>>("limit").minimum(1),
                               mcp::arg<int>("count").default_value(5));
            const Entries named_wire{{"limit", std::nullopt}, {"n", 42}};
            ObjectReader named_reader{named_wire};
            const auto [identifier, limit, count] = named.decode(named_reader);
            check(identifier.value == 42 && limit.is_null() && count == 5,
                  "named arguments resolve JSON-free values and retain "
                  "descriptor order");
            const Entries missing_limit{{"id", 1}, {"count", 6}};
            ObjectReader missing_reader{missing_limit};
            check(std::get<1>(named.decode(missing_reader)).is_missing(),
                  "named argument distinguishes missing from null");
            const Entries duplicate_names{{"id", 1}, {"n", 1}};
            ObjectReader duplicate_named_reader{duplicate_names};
            rejects([&] { (void)named.decode(duplicate_named_reader); },
                    "multiple names supplied");
            Entries output;
            ObjectWriter presence_output{output};
            presence_output.begin_object();
            auto null_child = presence_output.member("null");
            mcp::write_value(null_child, mcp::presence<int>{nullptr});
            auto value_child = presence_output.member("number");
            mcp::write_value(value_child, mcp::presence<int>{std::in_place, 7});
            auto absent_child = presence_output.member("absent");
            rejects(
                [&] { mcp::write_value(absent_child, mcp::presence<int>{}); },
                "$.absent");
            auto ambiguous_child = presence_output.member("ambiguous");
            rejects(
                [&] {
                    mcp::write_value(ambiguous_child,
                                     mcp::presence<std::optional<int>>{
                                         std::in_place, std::nullopt});
                },
                "$.ambiguous");
            check(!output[0].second && output[1].second == 7,
                  "presence writes null and present values without JSON");
        }
        const Entries record_data{
            {"input", 4}, {"n", 3}, {"limit", std::nullopt}};
        ObjectReader object_reader{record_data};
        const auto typed_record = mcp::read_value<RecordIo>(object_reader);
        check(typed_record.count == 3 && !typed_record.limit &&
                  typed_record.input_only == 4,
              "reflected reader resolves aliases and null without JSON");
        Entries record_output;
        ObjectWriter object_writer{record_output};
        mcp::write_value(object_writer, typed_record);
        check(record_output == Entries{{"count", 3}, {"output", 9}},
              "reflected writer uses canonical names and output policies "
              "without JSON");
        const Entries with_default{{"input", 4}};
        ObjectReader default_reader{with_default};
        check(mcp::read_value<RecordIo>(default_reader).count == 2,
              "reflected reader fills defaults");
        const Entries duplicate{{"input", 4}, {"count", 3}, {"n", 3}};
        ObjectReader duplicate_reader{duplicate};
        rejects([&] { (void)mcp::read_value<RecordIo>(duplicate_reader); },
                "multiple names supplied");
        const Entries unexpected{{"input", 4}, {"output", 3}};
        ObjectReader unexpected_reader{unexpected};
        rejects([&] { (void)mcp::read_value<RecordIo>(unexpected_reader); },
                "$.output");
        const Entries out_of_bounds{{"input", 4}, {"n", 0}};
        ObjectReader bounds_reader{out_of_bounds};
        rejects([&] { (void)mcp::read_value<RecordIo>(bounds_reader); }, "$.n");
        const std::array<std::optional<int>, 2> elements{7, std::nullopt};
        ArrayReader sequence_reader{elements, std::nullopt};
        const auto sequence =
            mcp::read_value<std::vector<std::optional<int>>>(sequence_reader);
        check(sequence == std::vector<std::optional<int>>{7, std::nullopt},
              "nested optional and vector decode without JSON");
        std::vector<std::optional<int>> written;
        ArrayWriter sequence_writer{written, std::nullopt};
        mcp::write_value(sequence_writer, elements);
        check(written == sequence && mcp::read_value<decltype(elements)>(
                                         sequence_reader) == elements,
              "fixed and dynamic sequences share traversal");
        rejects<std::runtime_error>(
            [&] {
                (void)mcp::read_value<std::array<std::optional<int>, 1>>(
                    sequence_reader);
            },
            "length 1");
        rejects<std::runtime_error>(
            [&] {
                (void)mcp::read_value<std::array<std::optional<int>, 3>>(
                    sequence_reader);
            },
            "length 3");

        const auto array_schema = mcp::schema<std::array<int, 2>>();
        check(array_schema["items"]["type"] == "integer" &&
                  array_schema["minItems"] == 2 &&
                  array_schema["maxItems"] == 2,
              "array schema publishes exact length and item type");
        check(mcp::decode<std::array<int, 2>>(Json::array({1, 2})) ==
                  std::array<int, 2>{1, 2},
              "array JSON round-trip");
        check(mcp::encode(std::array<int, 0>{}) == Json::array(),
              "zero-length array encoded as array");
        rejects([] { (void)mcp::decode<std::array<int, 2>>(Json::array({1})); },
                "length 2");
        rejects(
            [] {
                (void)mcp::decode<std::array<int, 2>>(Json::array({1, 2, 3}));
            },
            "length 2");
        rejects(
            [] {
                (void)mcp::decode<std::array<int, 2>>(Json::array({1, false}),
                                                      "$.items");
            },
            "$.items[1]");
        const auto legacy_ports = mcp::decode<std::vector<std::optional<Port>>>(
            Json::array({443, nullptr}));
        check(legacy_ports.at(0)->value == 443 && !legacy_ports.at(1) &&
                  mcp::encode(legacy_ports) == Json::array({443, nullptr}),
              "nested sequences preserve legacy JSON codecs");
        rejects(
            [] {
                (void)mcp::decode<std::vector<Port>>(Json::array({0}),
                                                     "$.ports");
            },
            "$.ports[0]");
        IntegerChannel channel;
        mcp::write_value(channel, NumericId{42});
        check(channel.value == 42 &&
                  mcp::read_value<NumericId>(channel).value == 42,
              "scalar codecs use the value reader and writer without a JSON "
              "value");
        check(mcp::encode(NumericId{42}) == 42 &&
                  mcp::decode<NumericId>(Json(42)).value == 42,
              "generic custom codecs work on the existing JSON facade");
        rejects([] { (void)mcp::decode<NumericId>(Json(false), "$.id"); },
                "$.id");
        const auto input_contract = mcp::schema<Projected>();
        const auto output_contract =
            mcp::schema<Projected>(mcp::SchemaDirection::Output);
        check(input_contract["properties"]["label"]["minLength"] == 1,
              "input constraint follows wire name");
        check(input_contract["properties"]["count"]["default"] == 2,
              "input contract publishes default");
        check(input_contract["required"] == Json::array({"label"}),
              "default permits missing input");
        check(output_contract["required"] == Json::array({"label", "count"}),
              "emitted defaulted member is required");
        check(input_contract["properties"]["n"]["default"] == 2 &&
                  !output_contract["properties"].contains("n") &&
                  !output_contract.contains("allOf"),
              "aliases only appear in the input contract");
        check(!output_contract["properties"]["label"].contains("minLength") &&
                  !output_contract["properties"]["count"].contains("default"),
              "output uses its own metadata");
        check(!input_contract["properties"].contains("secret") &&
                  !output_contract["properties"].contains("secret"),
              "ignored field is absent from both contracts");
        const auto nested = mcp::schema<std::optional<std::vector<Projected>>>(
            mcp::SchemaDirection::Output);
        check(nested["anyOf"][0]["items"] == output_contract,
              "direction propagates through nullable containers");
        check(mcp::schema<Projected>() == input_contract,
              "direction is restored after nested generation");
        auto projected = mcp::decode<Projected>(Json{{"label", "entered"}});
        check(projected.input == "entered" && projected.output == "initial" &&
                  projected.count == 2 && *projected.private_data == 7,
              "decode only sets input fields");
        check(mcp::encode(projected) ==
                  Json{{"label", "initial"}, {"count", 2}},
              "encode only serializes output fields");
        rejects(
            [] {
                (void)mcp::decode<Projected>(
                    Json{{"label", "ok"}, {"secret", 0}});
            },
            "unknown property");
        rejects([] { (void)mcp::decode<Projected>(Json{{"label", ""}}); },
                "minLength");
        const auto aliased =
            mcp::decode<Projected>(Json{{"label", "ok"}, {"n", 4}});
        check(mcp::encode(aliased) == Json{{"label", "initial"}, {"count", 4}},
              "an alias decodes and encodes using the canonical name");
        rejects(
            [] {
                (void)mcp::decode<Projected>(
                    Json{{"label", "ok"}, {"count", 1}, {"n", 1}});
            },
            "multiple names supplied");
        const auto named_aliases = mcp::arguments(mcp::arg<int>("count")
                                                      .alias(std::string{"n"})
                                                      .alias("number")
                                                      .minimum(1));
        check(std::get<0>(named_aliases.decode(Json{{"number", 2}})) == 2,
              "named argument alias is owned");
        rejects(
            [&] { (void)named_aliases.decode(Json{{"n", 1}, {"number", 1}}); },
            "multiple names supplied");
        rejects([&] { (void)named_aliases.decode(Json{{"n", 0}}); },
                R"(["n"])");
        rejects([&] { (void)named_aliases.decode(Json::object()); },
                "required property is missing");
        rejects<std::logic_error>(
            [] {
                (void)mcp::arguments(mcp::arg<int>("a").alias("b"),
                                     mcp::arg<int>("b"))
                    .schema();
            },
            "duplicate field or argument name");
        rejects<std::logic_error>(
            [] {
                (void)mcp::arguments(mcp::arg<int>("a").alias("a")).schema();
            },
            "duplicate field or argument name");
        rejects<std::logic_error>(
            [] { (void)mcp::arguments(mcp::arg<int>("a").alias("")).schema(); },
            "names must not be empty");
        const auto patch_schema = mcp::schema<Patch>();
        check(patch_schema.at("required") == Json::array({"required"}),
              "only explicitly required presence is required");
        check(patch_schema["properties"]["limit"]["default"] == 2,
              "presence default is published");
        check(patch_schema["properties"]["label"]["minLength"] == 1,
              "presence retains value constraints");
        const auto missing = mcp::decode<Patch>(Json{{"required", nullptr}});
        check(missing.label.is_missing() && missing.limit.value() == 2 &&
                  missing.required.is_null(),
              "missing, default and null remain distinct");
        const auto first_wire = mcp::encode(missing);
        check(!first_wire.contains("label") && first_wire["required"].is_null(),
              "missing is omitted, null is emitted");
        const auto clear = mcp::decode<Patch>(
            Json{{"label", nullptr}, {"limit", nullptr}, {"required", 0}});
        check(clear.label.is_null() && clear.limit.is_null() &&
                  clear.required.value() == 0,
              "explicit null bypasses default and constraints");
        check(mcp::encode(clear) ==
                  Json{{"label", nullptr}, {"limit", nullptr}, {"required", 0}},
              "round-trip of nulls and concrete value");
        const auto edit =
            mcp::decode<Patch>(Json{{"label", "é"}, {"required", 2}});
        check(edit.label.value() == "é", "present value is accessible");
        rejects([] { (void)mcp::decode<Patch>(Json::object()); },
                "required property is missing");
        rejects([] { (void)mcp::encode(Patch{}); },
                "required property is missing");
        rejects(
            [] {
                (void)mcp::decode<Patch>(Json{{"label", ""}, {"required", 0}});
            },
            "minLength");
        rejects([] { (void)mcp::encode(mcp::presence<int>{}); },
                "absent value");
        rejects(
            [] {
                (void)mcp::encode(mcp::presence<std::optional<int>>{
                    std::in_place, std::nullopt});
            },
            "cannot encode as null");
        const auto presence_args =
            mcp::arguments(mcp::arg<mcp::presence<int>>("value").minimum(1));
        check(std::get<0>(presence_args.decode(Json::object())).is_missing(),
              "missing named argument");
        check(std::get<0>(presence_args.decode(Json{{"value", nullptr}}))
                  .is_null(),
              "null named argument");
        check(std::get<0>(presence_args.decode(Json{{"value", 7}})).value() ==
                  7,
              "present named argument");
        rejects([&] { (void)presence_args.decode(Json{{"value", 0}}); },
                "minimum");
        const auto bounds = mcp::schema<Bounded>().at("properties");
        check(bounds.at("text").at("minLength") == 1 &&
                  bounds.at("text").at("maxLength") == 2,
              "text length bounds are published");
        check(bounds.at("count").at("minimum") == 1 &&
                  bounds.at("count").at("maximum") == 3 &&
                  bounds.at("count").at("default") == 2,
              "nullable value bounds and default are published");
        const auto unicode = std::string("é😀");
        const auto valid = mcp::decode<Bounded>(Json{{"text", unicode}});
        check(valid.text == unicode && valid.count == 2,
              "Unicode length and missing value default");
        const auto explicit_null =
            mcp::decode<Bounded>(Json{{"text", "x"}, {"count", nullptr}});
        check(!explicit_null.count &&
                  mcp::encode(explicit_null).at("count").is_null(),
              "nullable value bypasses numeric bounds");
        rejects([] { (void)mcp::decode<Bounded>(Json{{"text", ""}}); },
                "minLength");
        rejects(
            [] {
                (void)mcp::decode<Bounded>(Json{{"text", "x"}, {"count", 4}});
            },
            "maximum");
        rejects([] { (void)mcp::encode(Bounded{"abc", 1}); }, "maxLength");
        rejects([] { (void)mcp::encode(Bounded{"x", 0}); }, "minimum");

        const auto bounded_args =
            mcp::arguments(mcp::arg<double>("value").minimum(0.5).maximum(1.5));
        check(
            bounded_args.schema().at("properties").at("value").at("minimum") ==
                0.5,
            "arguments share bound schema");
        check(std::get<0>(bounded_args.decode(Json{{"value", 1.5}})) == 1.5,
              "inclusive bound");
        rejects([&] { (void)bounded_args.decode(Json{{"value", 0.25}}); },
                "minimum");
        const auto float_args =
            mcp::arguments(mcp::arg<float>("value").minimum(1.0f));
        rejects(
            [&] {
                (void)float_args.decode(
                    Json{{"value", std::nextafter(1.0, 0.0)}});
            },
            "minimum");
        rejects<std::logic_error>(
            [] {
                (void)mcp::arguments(
                    mcp::arg<int>("value").minimum(2).maximum(1))
                    .schema();
            },
            "minimum exceeds maximum");
        rejects<std::logic_error>(
            [] {
                (void)mcp::arguments(
                    mcp::arg<double>("value").maximum(
                        std::numeric_limits<double>::infinity()))
                    .schema();
            },
            "non-finite bound");
        const auto invalid_default =
            mcp::arguments(mcp::arg<int>("value").minimum(2).default_value(1));
        rejects([&] { (void)invalid_default.schema(); }, "minimum");
        rejects([&] { (void)invalid_default.decode(Json::object()); },
                "minimum");
        check(mcp::decode<std::uint8_t>(Json(255)) == 255,
              "uint8 upper boundary");
        rejects([] { (void)mcp::decode<std::uint8_t>(Json(256)); },
                "out of range");
        rejects([] { (void)mcp::decode<unsigned>(Json(-1)); });
        check(mcp::decode<std::int8_t>(Json(-128)) == -128,
              "int8 lower boundary");
        rejects([] { (void)mcp::decode<std::int8_t>(Json(-129)); });
        rejects([] {
            (void)mcp::decode<std::int64_t>(
                Json(std::numeric_limits<std::uint64_t>::max()));
        });
        check(mcp::decode<std::uint64_t>(
                  Json(std::numeric_limits<std::uint64_t>::max())) ==
                  std::numeric_limits<std::uint64_t>::max(),
              "uint64 exact upper bound");
        check(mcp::decode<char>(Json(42)) == 42,
              "character integer range helper");
        rejects([] { (void)mcp::decode<int>(Json(1.5)); });
        check(mcp::decode<int>(Json(2.0)) == 2,
              "mathematical integer float accepted");
        check(mcp::decode<unsigned>(Json(-0.0)) == 0,
              "negative floating zero is an integer zero");
        rejects([] {
            (void)mcp::decode<int>(
                Json(std::numeric_limits<double>::infinity()));
        });
        rejects([] {
            (void)mcp::decode<int>(
                Json(std::numeric_limits<double>::quiet_NaN()));
        });
        const auto signed_upper = std::ldexp(1.0, 63);
        const auto unsigned_upper = std::ldexp(1.0, 64);
        check(mcp::decode<std::int64_t>(Json(-signed_upper)) ==
                  std::numeric_limits<std::int64_t>::min(),
              "exact signed floating lower boundary");
        rejects([&] { (void)mcp::decode<std::int64_t>(Json(signed_upper)); },
                "out of range");
        rejects([&] {
            (void)mcp::decode<std::int64_t>(Json(std::nextafter(
                -signed_upper, -std::numeric_limits<double>::infinity())));
        });
        check(mcp::decode<std::int64_t>(Json(std::nextafter(
                  signed_upper, 0.0))) == INT64_C(9223372036854774784),
              "last representable double below signed upper bound");
        rejects([&] { (void)mcp::decode<std::uint64_t>(Json(unsigned_upper)); },
                "out of range");
        rejects([] { (void)mcp::decode<std::uint64_t>(Json(-1.0)); });
        check(mcp::decode<std::uint64_t>(Json(std::nextafter(
                  unsigned_upper, 0.0))) == UINT64_C(18446744073709549568),
              "last representable double below unsigned upper bound");
        rejects([] {
            (void)mcp::decode<std::int64_t>(Json(
                static_cast<double>(std::numeric_limits<std::int64_t>::max())));
        });
        rejects([] {
            (void)mcp::decode<std::uint64_t>(Json(static_cast<double>(
                std::numeric_limits<std::uint64_t>::max())));
        });
        rejects([] { (void)mcp::decode<int>(Json("2")); });
        rejects([] { (void)mcp::decode<int>(Json(true)); });
        rejects([] { (void)mcp::decode<bool>(Json(1)); });
        check(mcp::decode<bool>(Json(false)) == false,
              "boolean remains boolean");
        rejects([] { (void)mcp::decode<float>(Json(1e100)); });
        rejects([] { (void)mcp::decode<float>(Json(1e-100)); }, "underflows");
        rejects([] {
            (void)mcp::decode<double>(
                Json(std::numeric_limits<double>::infinity()));
        });
        rejects([] {
            (void)mcp::encode(std::numeric_limits<double>::quiet_NaN());
        });
        check(mcp::decode<double>(Json(2)) == 2.0,
              "integer JSON accepted as number");
        check(mcp::schema<std::uint8_t>()["maximum"] == 255,
              "integer bounds in schema");

        const auto schema = mcp::schema<Search>();
        check(schema["required"] == Json::array({"query", "limit", "address"}),
              "required vs nullable vs default");
        check(schema["properties"]["case_sensitive"]["default"] == false,
              "default in schema");
        check(schema["additionalProperties"] == false, "closed object schema");
        check(!schema["properties"].contains("internal"),
              "undescribed field has no codec or schema");
        check(schema["properties"]["limit"]["anyOf"][1]["type"] == "null",
              "nullable schema");

        Json input = {{"query", "hello"},
                      {"limit", nullptr},
                      {"address", {{"city", "Aparecida"}}}};
        auto decoded = mcp::decode<Search>(input);
        check(decoded.query == "hello" && !decoded.limit &&
                  !decoded.case_sensitive && !decoded.tag,
              "typed decoding and defaults");
        check(*decoded.internal.secret == 73,
              "undescribed C++ field retains its initializer");
        auto output = mcp::encode(decoded);
        check(output.contains("limit") && output["limit"].is_null(),
              "required optional emits null");
        check(!output.contains("tag") && !output.contains("internal"),
              "omittable null and hidden type are omitted");
        rejects(
            [&] {
                auto copy = input;
                copy.erase("limit");
                (void)mcp::decode<Search>(copy);
            },
            "limit");
        rejects([&] {
            auto copy = input;
            copy["case_sensitive"] = nullptr;
            (void)mcp::decode<Search>(copy);
        });
        rejects(
            [&] {
                auto copy = input;
                copy["internal"] = "secret";
                (void)mcp::decode<Search>(copy);
            },
            "unknown property");
        rejects(
            [&] {
                auto copy = input;
                copy["address"]["city"] = 8;
                (void)mcp::decode<Search>(copy);
            },
            "$[\"address\"][\"city\"]");
        input["tag"] = nullptr;
        check(!mcp::decode<Search>(input).tag,
              "explicit null and missing collapse for omittable optional");
        input["tag"] = "local";
        check(mcp::decode<Search>(input).tag == "local",
              "present optional decoded");
        check(mcp::decode<NullDefault>(Json::object()).value == std::nullopt,
              "explicit null default is engaged metadata");
        check(mcp::schema<NullDefault>()["properties"]["value"]["default"]
                  .is_null(),
              "null default generated");
        check(mcp::decode<OptionalDefault>(Json::object()).value == 7,
              "optional nonnull default applied");
        check(mcp::encode(OptionalDefault{})["value"].is_null(),
              "explicit null survives an omittable field with nonnull default");
        const auto null_input = mcp::encode_input(OptionalDefault{});
        check(null_input.contains("value") && null_input["value"].is_null() &&
                  !mcp::decode<OptionalDefault>(null_input).value,
              "typed input preserves explicit null rather than triggering the "
              "default");

        const auto named = mcp::arguments(mcp::arg<int>("a"),
                                          mcp::arg<int>("b").default_value(10));
        static_assert(
            std::same_as<decltype(named)::tuple_type, std::tuple<int, int>>);
        const auto args = named.decode(Json{{"a", 4}});
        check(std::apply([](int a, int b) { return a + b; }, args) == 14,
              "named typed invocation");
        check(named.schema()["required"] == Json::array({"a"}),
              "named argument schema");
        const auto projected_default =
            directional_default.schema()["properties"]["record"]["default"];
        check(projected_default == Json{{"count", 3}, {"input", 7}},
              "nested default follows the input schema projection");
        const auto &[resolved_default] =
            directional_default.decode(Json::object());
        check(resolved_default.count == 3 && resolved_default.input_only == 7 &&
                  resolved_default.output_only == 42,
              "omission restores the C++ default value");
        rejects([&] { (void)named.decode(Json{{"a", 1}, {"extra", 3}}); });
        rejects([&] { (void)named.decode(Json{{"a", "1"}}); });
        auto dynamically_named =
            mcp::arguments(mcp::arg<int>(std::string("owned-name")));
        check(std::get<0>(dynamically_named.decode(Json{{"owned-name", 3}})) ==
                  3,
              "argument metadata owns names");
        check(mcp::arguments().decode(Json::object()) == std::tuple{},
              "zero-argument tool");
        rejects([] { (void)mcp::arguments().decode(Json{{"unexpected", 1}}); });
        rejects<std::logic_error>(
            [] {
                (void)mcp::arguments(mcp::arg<int>("a"), mcp::arg<int>("a"))
                    .schema();
            },
            "duplicate");

        check(mcp::decode<Port>(Json(8080)).value == 8080,
              "custom codec decode");
        check(mcp::encode(Port{8080}) == 8080, "custom codec encode");
        rejects([] { (void)mcp::decode<Port>(Json(0)); });
        rejects([] { (void)mcp::encode(Port{0}); });
        rejects([] {
            (void)mcp::arguments(mcp::arg<Port>("port").default_value(Port{0}))
                .schema();
        });
        const auto recursive_schema = mcp::schema<Recursive>();
        check(recursive_schema["type"] == "object" &&
                  recursive_schema["properties"]["children"]["items"]["$ref"] ==
                      "#/$defs/mcp_type_0",
              "recursive root is an object with a local reference");
        check(recursive_schema["$defs"]["mcp_type_0"]["properties"]["children"]
                              ["items"]["$ref"] == "#/$defs/mcp_type_0",
              "definition contains its self-reference");
        const auto forest = mcp::schema<Forest>();
        check(forest["$defs"].size() == 1 &&
                  forest["properties"]["secondary"]["$ref"] ==
                      "#/$defs/mcp_type_0",
              "repeated recursive types share their definition");
        check(mcp::schema<Recursive>() == recursive_schema,
              "schema names are deterministic per document");
        const auto mutual = mcp::schema<RecursiveFirst>();
        check(mutual["properties"]["children"]["items"]["properties"]["parents"]
                    ["items"]["$ref"] == "#/$defs/mcp_type_0",
              "mutually recursive types link to the ancestor definition");
        rejects<std::logic_error>([] { (void)mcp::schema<SchemaCollision>(); },
                                  "duplicate schema definition");
        check(mcp::schema<Recursive>() == recursive_schema,
              "failed generation restores the document context");
        const Json tree = {
            {"children", Json::array({Json{{"children", Json::array()}}})}};
        check(mcp::encode(mcp::decode<Recursive>(tree)) == tree,
              "recursive value round-trips");
        mcp::Server tree_server{"recursive", "1"};
        tree_server.add_tool(
            "forest", "", mcp::arguments(mcp::arg<Recursive>("input")),
            [](Recursive input) {
                return std::vector<Recursive>{std::move(input)};
            });
        const auto advertised = tree_server.list_tools()["tools"][0];
        check(advertised["inputSchema"].contains("$defs") &&
                  advertised["outputSchema"].contains("$defs") &&
                  !advertised["outputSchema"]["properties"]["value"].contains(
                      "$defs"),
              "tool schemas put recursive definitions at each document root");
        check(mcp::schema<int>()["type"] == "integer",
              "schema guard unwinds after recursion failure");

        const std::vector<bool> booleans{true, false};
        check(mcp::encode(booleans) == Json::array({true, false}),
              "vector<bool> serialization");
        check(mcp::decode<std::vector<std::optional<int>>>(
                  Json::array({1, nullptr, 3}))[1] == std::nullopt,
              "nested containers");
        rejects(
            [] {
                (void)mcp::decode<std::vector<int>>(Json::array({1, "bad"}));
            },
            "$[1]");

        int visited = 0;
        mcp::visit_fields(decoded, [token = std::make_unique<int>(1),
                                    &visited](const auto &, const auto &) {
            visited += *token;
        });
        check(visited == 5, "typed visitor accepts move-only functor");
        IndexedRecord indexed{{"move me", IndexedChild{{7}}, true}};
        std::string moved_field;
        mcp::visit_fields(std::move(indexed), [&](const auto &, auto &&member) {
            using Member = decltype(member);
            static_assert(std::is_rvalue_reference_v<Member>);
            if constexpr (std::same_as<std::remove_cvref_t<Member>,
                                       std::string>) {
                moved_field = std::move(member);
            } else if constexpr (std::same_as<std::remove_cvref_t<Member>,
                                              IndexedChild>) {
                check(mcp::get_field<0>(member) == 7,
                      "later indexed field survives moving another field");
            } else if constexpr (std::same_as<std::remove_cvref_t<Member>,
                                              bool>) {
                check(member, "independent indexed field retains its value");
            }
        });
        check(moved_field == "move me",
              "rvalue visitation supports moving individual indexed fields");

        std::cout << "typing_tests: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "typing_tests failed: " << error.what() << '\n';
        return 1;
    }
}
