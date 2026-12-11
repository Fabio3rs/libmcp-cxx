#pragma once

#include <mcp/container_traits.hpp>
#include <mcp/detail/alternative_codec.hpp>
#include <mcp/detail/json_value_io.hpp>
#include <mcp/detail/object_codec.hpp>
#include <mcp/detail/schema_json.hpp>
#include <mcp/detail/sequence_codec.hpp>
#include <mcp/reflection.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mcp {

// JSON schema, reading, and writing are independently detectable.
template <class T>
concept SchemaProvider = requires {
    {
        codec<std::remove_cvref_t<T>>::make_schema(SchemaDirection::Input)
    } -> std::same_as<Schema>;
} || requires {
    {
        codec<std::remove_cvref_t<T>>::schema(SchemaDirection::Input)
    } -> std::same_as<Json>;
} || requires {
    { codec<std::remove_cvref_t<T>>::schema() } -> std::same_as<Json>;
};

namespace detail {

template <class T> inline constexpr char schema_type_token = 0;

struct SchemaFrame {
    const void *type;
    SchemaDirection direction;
    std::optional<std::size_t> definition;
};

struct ResolvedSchemaFrame {
    const void *type;
    SchemaDirection direction;
    std::size_t definition;
};

struct SchemaContext {
    std::vector<SchemaFrame> active;
    std::vector<ResolvedSchemaFrame> defined;
    std::vector<SchemaDefinition> definitions;
    std::size_t next_id = 0;
};

inline SchemaContext *&active_schema_context() {
    static thread_local SchemaContext *context = nullptr;
    return context;
}
inline SchemaDirection &active_schema_direction() {
    static thread_local auto direction = SchemaDirection::Input;
    return direction;
}

class schema_direction_scope {
  public:
    explicit schema_direction_scope(SchemaDirection direction)
        : previous_(std::exchange(active_schema_direction(), direction)) {}
    ~schema_direction_scope() { active_schema_direction() = previous_; }
    schema_direction_scope(const schema_direction_scope &) = delete;
    schema_direction_scope(schema_direction_scope &&) = delete;
    schema_direction_scope &operator=(schema_direction_scope &&) = delete;
    schema_direction_scope &operator=(const schema_direction_scope &) = delete;

  private:
    SchemaDirection previous_;
};

class schema_document_scope {
  public:
    explicit schema_document_scope(SchemaDirection direction)
        : previous_(std::exchange(active_schema_context(), &context_)),
          direction_(direction) {}
    ~schema_document_scope() { active_schema_context() = previous_; }
    schema_document_scope(const schema_document_scope &) = delete;
    schema_document_scope(schema_document_scope &&) = delete;
    schema_document_scope &operator=(schema_document_scope &&) = delete;
    schema_document_scope &operator=(const schema_document_scope &) = delete;

    std::vector<SchemaDefinition> &definitions() {
        return context_.definitions;
    }

  private:
    SchemaContext context_;
    SchemaContext *previous_;
    schema_direction_scope direction_;
};

template <class Generator>
Json schema_document(SchemaDirection direction, Generator &&generate) {
    schema_document_scope document(direction);
    auto root = std::forward<Generator>(generate)();
    return schema_with_definitions(std::move(root), document.definitions());
}

class schema_frame_scope {
  public:
    schema_frame_scope(SchemaContext &context, const void *type,
                       SchemaDirection direction)
        : context_(context) {
        context_.active.push_back(
            {.type = type, .direction = direction, .definition = std::nullopt});
    }
    ~schema_frame_scope() { context_.active.pop_back(); }
    schema_frame_scope(const schema_frame_scope &) = delete;
    schema_frame_scope(schema_frame_scope &&) = delete;
    schema_frame_scope &operator=(schema_frame_scope &&) = delete;
    schema_frame_scope &operator=(const schema_frame_scope &) = delete;

  private:
    SchemaContext &context_;
};

inline std::string schema_definition_name(std::size_t id) {
    return "mcp_type_" + std::to_string(id);
}

template <class Generator>
Schema schema_node(const void *type, SchemaDirection direction,
                   Generator &&generate) {
    auto &context = *active_schema_context();
    const auto matches = [&](const auto &frame) {
        return frame.type == type && frame.direction == direction;
    };
    if (const auto active =
            std::find_if(context.active.begin(), context.active.end(), matches);
        active != context.active.end()) {
        if (active->definition) {
            return Schema{
                ReferenceSchema{schema_definition_name(*active->definition)}};
        }
        const auto definition = context.next_id++;
        active->definition = definition;
        return Schema{ReferenceSchema{schema_definition_name(definition)}};
    }
    if (const auto defined = std::find_if(context.defined.begin(),
                                          context.defined.end(), matches);
        defined != context.defined.end()) {
        return Schema{
            ReferenceSchema{schema_definition_name(defined->definition)}};
    }
    constexpr std::size_t max_schema_depth = 128;
    if (context.active.size() >= max_schema_depth) {
        throw std::logic_error("schema nesting limit exceeded");
    }
    schema_frame_scope frame_scope(context, type, direction);
    schema_direction_scope direction_scope(direction);
    auto node = std::forward<Generator>(generate)();
    const auto &frame = context.active.back();
    if (frame.definition) {
        const auto id = *frame.definition;
        context.definitions.push_back({schema_definition_name(id), node});
        context.defined.push_back({
            .type = frame.type,
            .direction = frame.direction,
            .definition = id,
        });
    }
    return node;
}

template <SchemaProvider T>
Schema schema_value(SchemaDirection direction = active_schema_direction()) {
    using U = std::remove_cvref_t<T>;
    return schema_node(&schema_type_token<U>, direction, [&] {
        if constexpr (requires {
                          {
                              codec<U>::make_schema(direction)
                          } -> std::same_as<Schema>;
                      }) {
            return codec<U>::make_schema(direction);
        } else if constexpr (requires {
                                 {
                                     codec<U>::schema(direction)
                                 } -> std::same_as<Json>;
                             }) {
            return Schema{LegacyJsonSchema{codec<U>::schema(direction).dump()}};
        } else {
            return Schema{LegacyJsonSchema{codec<U>::schema().dump()}};
        }
    });
}

template <class T> SchemaNumber schema_number(T value) {
    if constexpr (std::floating_point<T>) {
        return static_cast<long double>(value);
    } else if constexpr (std::is_signed_v<T>) {
        return static_cast<std::int64_t>(value);
    } else {
        return static_cast<std::uint64_t>(value);
    }
}

} // namespace detail

template <SchemaProvider T>
[[nodiscard]] SchemaDocument
schema_model(SchemaDirection direction = SchemaDirection::Input) {
    detail::schema_document_scope document(direction);
    auto root = detail::schema_value<T>(direction);
    return {std::move(root), std::move(document.definitions())};
}

template <SchemaProvider T>
[[nodiscard]] Json schema(SchemaDirection direction) {
    if (detail::active_schema_context()) {
        return mcp::schema_json(detail::schema_value<T>(direction));
    }
    return mcp::schema_json(mcp::schema_model<T>(direction));
}

template <SchemaProvider T> [[nodiscard]] Json schema() {
    return mcp::schema<T>(detail::active_schema_direction());
}

template <class T>
[[nodiscard]] std::remove_cvref_t<T> decode(const Json &value,
                                            std::string path = "$") {
    using U = std::remove_cvref_t<T>;
    if constexpr (requires { codec<U>::decode(value, std::move(path)); }) {
        return codec<U>::decode(value, std::move(path));
    } else {
        detail::JsonValueReader reader(value, std::move(path));
        return mcp::read_value<U>(reader);
    }
}

template <class T> [[nodiscard]] Json encode(const T &value) {
    using U = std::remove_cvref_t<T>;
    if constexpr (requires { codec<U>::encode(value); }) {
        return codec<U>::encode(value);
    } else {
        Json result;
        detail::JsonValueWriter writer(result);
        mcp::write_value(writer, value);
        return result;
    }
}

template <class T>
    requires Decodable<T, detail::BasicJsonValueReader<SchemaDirection::Output>>
[[nodiscard]] std::remove_cvref_t<T> decode_output(const Json &value,
                                                   std::string path = "$") {
    detail::BasicJsonValueReader<SchemaDirection::Output> reader(
        value, std::move(path));
    return mcp::read_value<T>(reader);
}

template <class T>
    requires Encodable<T, detail::BasicJsonValueWriter<SchemaDirection::Input>>
[[nodiscard]] Json encode_input(const T &value) {
    Json result;
    detail::BasicJsonValueWriter<SchemaDirection::Input> writer(result);
    mcp::write_value(writer, value);
    return result;
}

template <> struct codec<bool> : detail::json_value_codec<bool> {
    static Schema make_schema(SchemaDirection /*unused*/) {
        return Schema{BooleanSchema{}};
    }
    static Json schema() { return mcp::schema<bool>(); }
};

template <std::integral T>
    requires(!std::same_as<T, bool>)
struct codec<T> : detail::json_value_codec<T> {
    static Schema make_schema(SchemaDirection /*unused*/) {
        Schema result{NumberSchema{.integer = true}};
        result.minimum =
            detail::schema_number(std::numeric_limits<T>::lowest());
        result.maximum = detail::schema_number(std::numeric_limits<T>::max());
        return result;
    }
    static Json schema() { return mcp::schema<T>(); }
};

template <std::floating_point T> struct codec<T> : detail::json_value_codec<T> {
    static Schema make_schema(SchemaDirection /*unused*/) {
        const auto bound = detail::json_number_bound<T>();
        NumberSchema number;
        const auto minimum = detail::json_minimum_nonzero_magnitude<T>();
        if (minimum != 0) {
            number.minimum_nonzero_magnitude = minimum;
        }
        Schema result{number};
        result.minimum = detail::schema_number(-bound);
        result.maximum = detail::schema_number(bound);
        return result;
    }
    static Json schema() { return mcp::schema<T>(); }
};

template <> struct codec<std::string> : detail::json_value_codec<std::string> {
    static Schema make_schema(SchemaDirection /*unused*/) {
        return Schema{StringSchema{}};
    }
    static Json schema() { return mcp::schema<std::string>(); }
};

template <detail::NamedEnum E>
struct codec<E> : detail::json_value_codec<E, detail::named_enum_codec<E>> {
    static Schema make_schema(SchemaDirection /*unused*/) {
        StringSchema result;
        for (const auto &entry : enum_traits<E>::values) {
            result.names.emplace_back(entry.name);
        }
        return Schema{std::move(result)};
    }
    static Json schema() { return mcp::schema<E>(); }
};

template <>
struct codec<std::monostate>
    : detail::json_value_codec<std::monostate, detail::monostate_codec> {
    static Schema make_schema(SchemaDirection /*unused*/) {
        return Schema{NullSchema{}};
    }
    static Json schema() { return mcp::schema<std::monostate>(); }
};

template <class... Ts>
    requires detail::TaggedVariant<std::variant<Ts...>>
struct codec<std::variant<Ts...>>
    : detail::json_value_codec<std::variant<Ts...>,
                               detail::tagged_variant_codec<Ts...>> {
    template <SchemaDirection> using contract_members = type_list<Ts...>;
    static Schema make_schema(SchemaDirection direction)
        requires(SchemaProvider<Ts> && ...)
    {
        using Codec = detail::tagged_variant_codec<Ts...>;
        TaggedVariantSchema result;
        std::size_t index = 0;
        (result.alternatives.push_back({
             std::string(Codec::names[index++]),
             std::make_shared<Schema>(detail::schema_value<Ts>(direction)),
         }),
         ...);
        return Schema{std::move(result)};
    }
    static Json schema()
        requires(SchemaProvider<Ts> && ...)
    {
        return mcp::schema<std::variant<Ts...>>();
    }
};

template <class... Ts> struct codec<untagged_variant<Ts...>> {
    using Value = untagged_variant<Ts...>;
    using Variant = decltype(Value::value);
    template <SchemaDirection> using contract_members = type_list<Ts...>;

    static Schema make_schema(SchemaDirection direction)
        requires(SchemaProvider<Ts> && ...)
    {
        if (direction == SchemaDirection::Output) {
            validate_output_contract();
        }
        return Schema{
            ChoiceSchema{{detail::schema_value<Ts>(direction)...}, true}};
    }
    static Json schema(SchemaDirection direction)
        requires(SchemaProvider<Ts> && ...)
    {
        return mcp::schema<Value>(direction);
    }

    static Value decode(const Json &value, std::string path)
        requires(Decodable<Ts, detail::JsonValueReader> && ...)
    {
        return {decode_unique(value, path, std::index_sequence_for<Ts...>{})};
    }

    static Json encode(const Value &value)
        requires((SchemaProvider<Ts> &&
                  Decodable<Ts, detail::JsonValueReader> &&
                  Encodable<Ts, detail::JsonValueWriter>) &&
                 ...)
    {
        validate_output_contract();
        if (value.value.valueless_by_exception()) {
            throw ValidationError("$", "variant has no value");
        }
        auto encoded = std::visit(
            [](const auto &item) { return mcp::encode(item); }, value.value);
        if (decode_unique(encoded, "$", std::index_sequence_for<Ts...>{})
                .index() != value.value.index()) {
            throw ValidationError(
                "$", "encoded value selects a different untagged alternative");
        }
        return encoded;
    }

  private:
    inline static std::atomic_bool symmetric_{false};
    inline static thread_local bool checking_output_ = false;

    static void validate_output_contract() {
        if (symmetric_.load(std::memory_order_relaxed)) {
            return;
        }
        if (checking_output_) {
            throw std::logic_error(
                "recursive untagged variant output is unsupported");
        }
        checking_output_ = true;
        struct Reset {
            Reset() = default;
            Reset(const Reset &) = delete;
            Reset(Reset &&) = delete;
            Reset &operator=(const Reset &) = delete;
            Reset &operator=(Reset &&) = delete;
            ~Reset() { checking_output_ = false; }
        } reset;
        // Compare complete documents without adding comparison-only definitions
        // to the surrounding tool schema.
        const auto standalone = []<class T>(SchemaDirection direction) {
            return detail::schema_document(
                direction, [&] { return mcp::schema<T>(direction); });
        };
        if (!((standalone.template operator()<Ts>(SchemaDirection::Input) ==
               standalone.template operator()<Ts>(SchemaDirection::Output)) &&
              ...)) {
            throw std::logic_error("untagged variant output requires identical "
                                   "input and output schemas");
        }
        symmetric_.store(true, std::memory_order_relaxed);
    }

    template <std::size_t... I>
    static Variant decode_unique(const Json &value, const std::string &path,
                                 std::index_sequence<I...> /*unused*/) {
        std::optional<Variant> match;
        const auto try_alternative = [&]<std::size_t Index> {
            using T = std::variant_alternative_t<Index, Variant>;
            std::optional<Variant> candidate;
            try {
                candidate.emplace(std::in_place_index<Index>,
                                  mcp::decode<T>(value, path));
            } catch (const ValidationError &) {
                return true;
            }
            if (match) {
                return false;
            }
            match.emplace(std::move(*candidate));
            return true;
        };
        if (!(try_alternative.template operator()<I>() && ...)) {
            throw ValidationError(path, "ambiguous untagged variant");
        }
        if (!match) {
            throw ValidationError(path,
                                  "no matching untagged variant alternative");
        }
        return std::move(*match);
    }
};

template <class T>
struct codec<std::optional<T>>
    : detail::json_value_codec<std::optional<T>, detail::optional_codec<T>> {
    template <SchemaDirection> using contract_members = type_list<T>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<T>
    {
        return Schema{ChoiceSchema{
            {detail::schema_value<T>(direction), Schema{NullSchema{}}},
            false,
        }};
    }
    static Json schema()
        requires SchemaProvider<T>
    {
        return mcp::schema<std::optional<T>>();
    }
};

template <class T>
struct codec<presence<T>>
    : detail::json_value_codec<presence<T>, detail::presence_codec<T>> {
    template <SchemaDirection> using contract_members = type_list<T>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<T>
    {
        return codec<std::optional<T>>::make_schema(direction);
    }
    static Json schema()
        requires SchemaProvider<T>
    {
        return mcp::schema<presence<T>>();
    }
};

template <class T, class Allocator>
struct codec<std::vector<T, Allocator>>
    : detail::json_value_codec<std::vector<T, Allocator>,
                               detail::vector_codec<T, Allocator>> {
    template <SchemaDirection> using contract_members = type_list<T>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<T>
    {
        ArraySchema result{};
        result.items =
            std::make_shared<Schema>(detail::schema_value<T>(direction));
        return Schema{std::move(result)};
    }
    static Json schema()
        requires SchemaProvider<T>
    {
        return mcp::schema<std::vector<T, Allocator>>();
    }
};

template <class T, std::size_t N>
struct codec<std::array<T, N>>
    : detail::json_value_codec<std::array<T, N>, detail::array_codec<T, N>> {
    template <SchemaDirection> using contract_members = type_list<T>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<T>
    {
        ArraySchema result{};
        result.items =
            std::make_shared<Schema>(detail::schema_value<T>(direction));
        result.min_items = container_traits<std::array<T, N>>::extent;
        result.max_items = result.min_items;
        return Schema{std::move(result)};
    }
    static Json schema()
        requires SchemaProvider<T>
    {
        return mcp::schema<std::array<T, N>>();
    }
};

namespace detail {

template <SchemaProvider... Ts>
Schema positional_schema(SchemaDirection direction) {
    ArraySchema result{};
    result.min_items = sizeof...(Ts);
    result.reject_extra_items = true;
    result.prefix = {schema_value<Ts>(direction)...};
    return Schema{std::move(result)};
}

template <SchemaProvider T>
Schema string_map_schema(SchemaDirection direction) {
    ObjectSchema result;
    result.additional_properties =
        std::make_shared<Schema>(schema_value<T>(direction));
    return Schema{std::move(result)};
}

} // namespace detail

template <class... Ts>
struct codec<std::tuple<Ts...>>
    : detail::json_value_codec<
          std::tuple<Ts...>,
          detail::positional_codec<std::tuple<Ts...>, Ts...>> {
    template <SchemaDirection> using contract_members = type_list<Ts...>;
    static Schema make_schema(SchemaDirection direction)
        requires(SchemaProvider<Ts> && ...)
    {
        return detail::positional_schema<Ts...>(direction);
    }
    static Json schema()
        requires(SchemaProvider<Ts> && ...)
    {
        return mcp::schema<std::tuple<Ts...>>();
    }
};

template <class First, class Second>
struct codec<std::pair<First, Second>>
    : detail::json_value_codec<
          std::pair<First, Second>,
          detail::positional_codec<std::pair<First, Second>, First, Second>> {
    template <SchemaDirection>
    using contract_members = type_list<First, Second>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<First> && SchemaProvider<Second>
    {
        return detail::positional_schema<First, Second>(direction);
    }
    static Json schema()
        requires SchemaProvider<First> && SchemaProvider<Second>
    {
        return mcp::schema<std::pair<First, Second>>();
    }
};

template <class V, class Compare, class Allocator>
struct codec<std::map<std::string, V, Compare, Allocator>>
    : detail::json_value_codec<
          std::map<std::string, V, Compare, Allocator>,
          detail::string_map_codec<std::map<std::string, V, Compare, Allocator>,
                                   Compare, Allocator>> {
    template <SchemaDirection> using contract_members = type_list<V>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<V>
    {
        return detail::string_map_schema<V>(direction);
    }
    static Json schema()
        requires SchemaProvider<V>
    {
        return mcp::schema<std::map<std::string, V, Compare, Allocator>>();
    }
};

template <class V, class Hash, class Equal, class Allocator>
struct codec<std::unordered_map<std::string, V, Hash, Equal, Allocator>>
    : detail::json_value_codec<
          std::unordered_map<std::string, V, Hash, Equal, Allocator>,
          detail::string_map_codec<
              std::unordered_map<std::string, V, Hash, Equal, Allocator>, Hash,
              Equal, Allocator>> {
    template <SchemaDirection> using contract_members = type_list<V>;
    static Schema make_schema(SchemaDirection direction)
        requires SchemaProvider<V>
    {
        return detail::string_map_schema<V>(direction);
    }
    static Json schema()
        requires SchemaProvider<V>
    {
        return mcp::schema<
            std::unordered_map<std::string, V, Hash, Equal, Allocator>>();
    }
};

namespace detail {

template <class Descriptor>
void apply_descriptor_schema(Schema &schema, const Descriptor &descriptor) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        const auto &[lower, upper] = descriptor.constraints;
        if constexpr (std::same_as<typename Descriptor::constraint_type,
                                   std::string>) {
            if (lower) {
                schema.min_length = lower;
            }
            if (upper) {
                schema.max_length = upper;
            }
        } else {
            if (lower) {
                schema.minimum = schema_number(*lower);
            }
            if (upper) {
                schema.maximum = schema_number(*upper);
            }
        }
    }
}

template <class Tuple>
Schema object_schema(const Tuple &descriptors,
                     SchemaDirection direction = SchemaDirection::Input) {
    validate_descriptors(descriptors, direction);
    ObjectSchema result;
    result.reject_additional_properties = true;
    std::apply(
        [&](const auto &...descriptor) {
            (
                [&] {
                    using D = std::remove_cvref_t<decltype(descriptor)>;
                    if constexpr (accepts_input_v<D> || produces_output_v<D>) {
                        if (!participates<D>(direction)) {
                            return;
                        }
                        using V = D::value_type;
                        auto value_schema = [&] -> Schema {
                            if constexpr (SchemaProvider<V>) {
                                return schema_value<V>(direction);
                            } else {
                                throw std::logic_error(
                                    "missing schema for property " +
                                    descriptor.name);
                            }
                        }();
                        apply_descriptor_schema(value_schema, descriptor);
                        if (!descriptor.description.empty()) {
                            value_schema.description = descriptor.description;
                        }
                        if constexpr (accepts_input_v<D>) {
                            if (direction == SchemaDirection::Input &&
                                descriptor.default_value_storage) {
                                if constexpr (
                                    Encodable<V, BasicJsonValueWriter<
                                                     SchemaDirection::Input>> &&
                                    Decodable<V, JsonValueReader> &&
                                    std::constructible_from<
                                        std::remove_cvref_t<V>, const V &>) {
                                    auto value = mcp::encode_input(
                                        *descriptor.default_value_storage);
                                    const auto path = member_path(
                                        "$default", descriptor.name);
                                    validate_descriptor_value(
                                        descriptor, mcp::decode<V>(value, path),
                                        path);
                                    value_schema.json_default = value.dump();
                                } else {
                                    throw std::logic_error(
                                        "default value must be copyable and "
                                        "support JSON for property " +
                                        descriptor.name);
                                }
                            }
                        }
                        const auto aliases =
                            direction == SchemaDirection::Input
                                ? input_aliases(descriptor)
                                : std::span<const std::string>{};
                        const bool is_required =
                            direction == SchemaDirection::Input
                                ? descriptor.required()
                                : output_required(descriptor);
                        result.properties.push_back({
                            descriptor.name,
                            std::make_shared<Schema>(std::move(value_schema)),
                            {aliases.begin(), aliases.end()},
                            is_required,
                        });
                    }
                }(),
                ...);
        },
        descriptors);
    return Schema{std::move(result)};
}

} // namespace detail

namespace detail {

template <class T, std::size_t... I>
auto reflected_contract_members(std::index_sequence<I...>)
    -> type_list<field_value_t<T, I>...>;

} // namespace detail

template <Reflected T>
struct codec<T> : detail::json_value_codec<T, detail::reflected_codec<T>> {
    template <SchemaDirection Direction>
    using contract_members = decltype(detail::reflected_contract_members<T>(
        detail::reflected_indices_t<T, Direction>{}));

    static Schema make_schema(SchemaDirection direction) {
        return detail::object_schema(describe<T>(), direction);
    }
    static Json
    schema(SchemaDirection direction = detail::active_schema_direction()) {
        return mcp::schema<T>(direction);
    }
};

namespace detail {

template <SchemaDirection Direction, bool Reading, class T, class... Seen>
consteval bool supports_json_contract(type_list<Seen...> /*unused*/) {
    using Value = std::remove_cvref_t<T>;
    if constexpr (!type_list_contains_v<type_list<Seen...>, Value>) {
        if constexpr (!SchemaProvider<Value> ||
                      (Reading &&
                       !Decodable<Value, BasicJsonValueReader<Direction>>) ||
                      (!Reading &&
                       !Encodable<Value, BasicJsonValueWriter<Direction>>)) {
            return false;
        } else if constexpr (requires {
                                 typename codec<Value>::
                                     template contract_members<Direction>;
                             }) {
            // Check each branch independently. A recursive edge can revisit a
            // checked node while its sibling fields still require validation.
            return []<class... Members>(type_list<Members...>) {
                return (supports_json_contract<Direction, Reading, Members>(
                            type_list<Seen..., Value>{}) &&
                        ...);
            }(typename codec<Value>::template contract_members<Direction>{});
        }
    }
    return true;
}

template <SchemaDirection Direction, class T>
concept JsonReadableContract =
    std::is_void_v<T> ||
    supports_json_contract<Direction, true, T>(type_list<>{});

template <SchemaDirection Direction, class T>
concept JsonWritableContract =
    std::is_void_v<T> ||
    supports_json_contract<Direction, false, T>(type_list<>{});

} // namespace detail

} // namespace mcp
