#pragma once

#include <mcp/detail/alternative_codec.hpp>
#include <mcp/detail/json_value_io.hpp>
#include <mcp/detail/object_codec.hpp>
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
template<class T>
concept SchemaProvider = requires {
    { codec<std::remove_cvref_t<T>>::schema(SchemaDirection::Input) } -> std::same_as<Json>;
} || requires {
    { codec<std::remove_cvref_t<T>>::schema() } -> std::same_as<Json>;
};

namespace detail {

template<class T>
inline constexpr char schema_type_token = 0;

struct SchemaFrame {
    const void* type;
    SchemaDirection direction;
    std::optional<std::size_t> definition;
};

struct SchemaContext {
    std::vector<SchemaFrame> active;
    std::vector<SchemaFrame> defined;
    Json definitions;
    std::size_t next_id = 0;
};

inline thread_local SchemaContext* active_schema_context = nullptr;
inline thread_local SchemaDirection active_schema_direction = SchemaDirection::Input;

class schema_direction_scope {
public:
    explicit schema_direction_scope(SchemaDirection direction)
        : previous_(std::exchange(active_schema_direction, direction)) {}
    ~schema_direction_scope() { active_schema_direction = previous_; }
    schema_direction_scope(const schema_direction_scope&) = delete;
    schema_direction_scope& operator=(const schema_direction_scope&) = delete;

private:
    SchemaDirection previous_;
};

class schema_document_scope {
public:
    explicit schema_document_scope(SchemaDirection direction)
        : previous_(std::exchange(active_schema_context, &context)), direction_(direction) {}
    ~schema_document_scope() { active_schema_context = previous_; }
    schema_document_scope(const schema_document_scope&) = delete;
    schema_document_scope& operator=(const schema_document_scope&) = delete;

    SchemaContext context;

private:
    SchemaContext* previous_;
    schema_direction_scope direction_;
};

template<class Generator>
Json schema_document(SchemaDirection direction, Generator&& generate) {
    schema_document_scope document(direction);
    auto root = std::forward<Generator>(generate)();
    auto& definitions = document.context.definitions;
    if (definitions.empty()) return root;
    if (!root.is_object()) throw std::logic_error("recursive schema requires an object document");
    if (!root.contains("$defs")) root["$defs"] = Json::object();
    auto& existing = root["$defs"];
    if (!existing.is_object()) throw std::logic_error("schema $defs must be an object");
    for (auto& [name, definition] : definitions.items()) {
        if (existing.contains(name)) throw std::logic_error("duplicate schema definition: " + name);
        existing[name] = std::move(definition);
    }
    return root;
}

class schema_frame_scope {
public:
    schema_frame_scope(SchemaContext& context, const void* type, SchemaDirection direction)
        : context_(context) {
        context_.active.push_back({type, direction, std::nullopt});
    }
    ~schema_frame_scope() { context_.active.pop_back(); }
    schema_frame_scope(const schema_frame_scope&) = delete;
    schema_frame_scope& operator=(const schema_frame_scope&) = delete;

private:
    SchemaContext& context_;
};

inline std::string schema_definition_name(std::size_t id) {
    return "mcp_type_" + std::to_string(id);
}

template<class Generator>
Json schema_node(const void* type, SchemaDirection direction, Generator&& generate) {
    auto& context = *active_schema_context;
    const auto matches = [&](const SchemaFrame& frame) {
        return frame.type == type && frame.direction == direction;
    };
    if (const auto active = std::find_if(context.active.begin(), context.active.end(), matches);
        active != context.active.end()) {
        if (!active->definition) active->definition = context.next_id++;
        return {{"$ref", "#/$defs/" + schema_definition_name(*active->definition)}};
    }
    if (const auto defined = std::find_if(context.defined.begin(), context.defined.end(), matches);
        defined != context.defined.end()) {
        return {{"$ref", "#/$defs/" + schema_definition_name(*defined->definition)}};
    }
    if (context.active.size() >= 128) throw std::logic_error("schema nesting limit exceeded");
    schema_frame_scope frame_scope(context, type, direction);
    schema_direction_scope direction_scope(direction);
    auto node = std::forward<Generator>(generate)();
    const auto& frame = context.active.back();
    if (frame.definition) {
        context.definitions[schema_definition_name(*frame.definition)] = node;
        context.defined.push_back(frame);
    }
    return node;
}

} // namespace detail

template<SchemaProvider T>
[[nodiscard]] Json schema(SchemaDirection direction) {
    using U = std::remove_cvref_t<T>;
    const auto generate = [&] {
        return detail::schema_node(&detail::schema_type_token<U>, direction, [&] {
            if constexpr (requires { { codec<U>::schema(direction) } -> std::same_as<Json>; }) {
                return codec<U>::schema(direction);
            } else {
                return codec<U>::schema();
            }
        });
    };
    if (detail::active_schema_context) return generate();
    return detail::schema_document(direction, generate);
}

template<SchemaProvider T>
[[nodiscard]] Json schema() {
    return mcp::schema<T>(detail::active_schema_direction);
}

template<class T>
[[nodiscard]] std::remove_cvref_t<T> decode(const Json& value, std::string path = "$") {
    using U = std::remove_cvref_t<T>;
    if constexpr (requires { codec<U>::decode(value, std::move(path)); }) {
        return codec<U>::decode(value, std::move(path));
    } else {
        detail::JsonValueReader reader(value, std::move(path));
        return mcp::read_value<U>(reader);
    }
}

template<class T>
[[nodiscard]] Json encode(const T& value) {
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

template<>
struct codec<bool> : detail::json_value_codec<bool> {
    static Json schema() { return {{"type", "boolean"}}; }
};

template<std::integral T> requires (!std::same_as<T, bool>)
struct codec<T> : detail::json_value_codec<T> {
    static Json schema() {
        return {{"type", "integer"}, {"minimum", std::numeric_limits<T>::lowest()},
                {"maximum", std::numeric_limits<T>::max()}};
    }
};

template<std::floating_point T>
struct codec<T> : detail::json_value_codec<T> {
    static Json schema() {
        const auto bound = static_cast<Json::number_float_t>(detail::json_number_bound<T>());
        return {{"type", "number"}, {"minimum", -bound}, {"maximum", bound}};
    }
};

template<>
struct codec<std::string> : detail::json_value_codec<std::string> {
    static Json schema() { return {{"type", "string"}}; }
};

template<detail::NamedEnum E>
struct codec<E> : detail::json_value_codec<E, detail::named_enum_codec<E>> {
    static Json schema() {
        auto names = Json::array();
        for (const auto& entry : enum_traits<E>::values) names.push_back(entry.name);
        return {{"type", "string"}, {"enum", std::move(names)}};
    }
};

template<>
struct codec<std::monostate> : detail::json_value_codec<std::monostate, detail::monostate_codec> {
    static Json schema() { return {{"type", "null"}}; }
};

template<class... Ts> requires detail::TaggedVariant<std::variant<Ts...>>
struct codec<std::variant<Ts...>> : detail::json_value_codec<
    std::variant<Ts...>, detail::tagged_variant_codec<Ts...>> {
    static Json schema() requires (SchemaProvider<Ts> && ...) {
        using Codec = detail::tagged_variant_codec<Ts...>;
        auto alternatives = Json::array();
        std::size_t index = 0;
        (alternatives.push_back(Json{{"prefixItems", Json::array({
                Json{{"const", Codec::names[index++]}}, mcp::schema<Ts>()})}}), ...);
        return {{"type", "array"}, {"minItems", 2}, {"maxItems", 2}, {"oneOf", std::move(alternatives)}};
    }
};

template<class... Ts>
struct codec<untagged_variant<Ts...>> {
    using Value = untagged_variant<Ts...>;
    using Variant = decltype(Value::value);

    static Json schema(SchemaDirection direction) requires (SchemaProvider<Ts> && ...) {
        if (direction == SchemaDirection::Output) validate_output_contract();
        return {{"oneOf", Json::array({mcp::schema<Ts>(direction)...})}};
    }

    static Value decode(const Json& value, std::string path)
        requires (Decodable<Ts, detail::JsonValueReader> && ...) {
        return {decode_unique(value, path, std::index_sequence_for<Ts...>{})};
    }

    static Json encode(const Value& value)
        requires ((SchemaProvider<Ts> && Decodable<Ts, detail::JsonValueReader>
                   && Encodable<Ts, detail::JsonValueWriter>) && ...) {
        validate_output_contract();
        if (value.value.valueless_by_exception()) throw ValidationError("$", "variant has no value");
        auto encoded = std::visit([](const auto& item) { return mcp::encode(item); }, value.value);
        if (decode_unique(encoded, "$", std::index_sequence_for<Ts...>{}).index() != value.value.index()) {
            throw ValidationError("$", "encoded value selects a different untagged alternative");
        }
        return encoded;
    }

private:
    inline static std::atomic_bool symmetric_{false};
    inline static thread_local bool checking_output_ = false;

    static void validate_output_contract() {
        if (symmetric_.load(std::memory_order_relaxed)) return;
        if (checking_output_) throw std::logic_error("recursive untagged variant output is unsupported");
        checking_output_ = true;
        struct Reset {
            ~Reset() { checking_output_ = false; }
        } reset;
        // Compare complete documents without adding comparison-only definitions
        // to the surrounding tool schema.
        const auto standalone = []<class T>(SchemaDirection direction) {
            return detail::schema_document(direction, [&] { return mcp::schema<T>(direction); });
        };
        if (!((standalone.template operator()<Ts>(SchemaDirection::Input)
               == standalone.template operator()<Ts>(SchemaDirection::Output)) && ...)) {
            throw std::logic_error("untagged variant output requires identical input and output schemas");
        }
        symmetric_.store(true, std::memory_order_relaxed);
    }

    template<std::size_t... I>
    static Variant decode_unique(const Json& value, const std::string& path, std::index_sequence<I...>) {
        std::optional<Variant> match;
        const auto try_alternative = [&]<std::size_t Index>() {
            using T = std::variant_alternative_t<Index, Variant>;
            std::optional<Variant> candidate;
            try {
                candidate.emplace(std::in_place_index<Index>, mcp::decode<T>(value, path));
            } catch (const ValidationError&) {
                return true;
            }
            if (match) return false;
            match.emplace(std::move(*candidate));
            return true;
        };
        if (!(try_alternative.template operator()<I>() && ...)) {
            throw ValidationError(path, "ambiguous untagged variant");
        }
        if (!match) throw ValidationError(path, "no matching untagged variant alternative");
        return std::move(*match);
    }
};

template<class T>
struct codec<std::optional<T>> : detail::json_value_codec<std::optional<T>, detail::optional_codec<T>> {
    static Json schema() requires SchemaProvider<T> {
        return {{"anyOf", Json::array({mcp::schema<T>(), Json{{"type", "null"}}})}};
    }
};

template<class T>
struct codec<presence<T>> : detail::json_value_codec<presence<T>, detail::presence_codec<T>> {
    static Json schema() requires SchemaProvider<T> {
        return codec<std::optional<T>>::schema();
    }
};

template<class T, class Allocator>
struct codec<std::vector<T, Allocator>> : detail::json_value_codec<
    std::vector<T, Allocator>, detail::vector_codec<T, Allocator>> {
    static Json schema() requires SchemaProvider<T> {
        return {{"type", "array"}, {"items", mcp::schema<T>()}};
    }
};

template<class T, std::size_t N>
struct codec<std::array<T, N>> : detail::json_value_codec<std::array<T, N>, detail::array_codec<T, N>> {
    static Json schema() requires SchemaProvider<T> {
        return {{"type", "array"}, {"items", mcp::schema<T>()}, {"minItems", N}, {"maxItems", N}};
    }
};

namespace detail {

template<SchemaProvider... Ts>
Json positional_schema() {
    Json result{{"type", "array"}, {"minItems", sizeof...(Ts)}, {"items", false}};
    if constexpr (sizeof...(Ts) != 0) {
        result["prefixItems"] = Json::array({mcp::schema<Ts>()...});
    }
    return result;
}

template<SchemaProvider T>
Json string_map_schema() {
    return {{"type", "object"}, {"additionalProperties", mcp::schema<T>()}};
}

} // namespace detail

template<class... Ts>
struct codec<std::tuple<Ts...>> : detail::json_value_codec<
    std::tuple<Ts...>, detail::positional_codec<std::tuple<Ts...>, Ts...>> {
    static Json schema() requires (SchemaProvider<Ts> && ...) {
        return detail::positional_schema<Ts...>();
    }
};

template<class First, class Second>
struct codec<std::pair<First, Second>> : detail::json_value_codec<
    std::pair<First, Second>, detail::positional_codec<std::pair<First, Second>, First, Second>> {
    static Json schema() requires SchemaProvider<First> && SchemaProvider<Second> {
        return detail::positional_schema<First, Second>();
    }
};

template<class V, class Compare, class Allocator>
struct codec<std::map<std::string, V, Compare, Allocator>> : detail::json_value_codec<
    std::map<std::string, V, Compare, Allocator>,
    detail::string_map_codec<std::map<std::string, V, Compare, Allocator>, Compare, Allocator>> {
    static Json schema() requires SchemaProvider<V> { return detail::string_map_schema<V>(); }
};

template<class V, class Hash, class Equal, class Allocator>
struct codec<std::unordered_map<std::string, V, Hash, Equal, Allocator>> : detail::json_value_codec<
    std::unordered_map<std::string, V, Hash, Equal, Allocator>,
    detail::string_map_codec<std::unordered_map<std::string, V, Hash, Equal, Allocator>, Hash, Equal, Allocator>> {
    static Json schema() requires SchemaProvider<V> { return detail::string_map_schema<V>(); }
};

namespace detail {

template<class Descriptor>
void apply_descriptor_schema(Json& schema, const Descriptor& descriptor) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        const auto& [lower, upper] = descriptor.constraints;
        constexpr bool length = std::same_as<typename Descriptor::constraint_type, std::string>;
        if (lower) schema[length ? "minLength" : "minimum"] = mcp::encode(*lower);
        if (upper) schema[length ? "maxLength" : "maximum"] = mcp::encode(*upper);
    }
}

template<class Tuple>
Json object_schema(const Tuple& descriptors, SchemaDirection direction = SchemaDirection::Input) {
    validate_descriptors(descriptors, direction);
    auto properties = Json::object();
    auto required = Json::array();
    auto alias_groups = Json::array();
    std::apply([&](const auto&... descriptor) {
        ([&] {
            using D = std::remove_cvref_t<decltype(descriptor)>;
            if constexpr (accepts_input_v<D> || produces_output_v<D>) {
                if (!participates<D>(direction)) return;
                using V = typename D::value_type;
                auto property = mcp::schema<V>(direction);
                apply_descriptor_schema(property, descriptor);
                if (!descriptor.description.empty()) property["description"] = descriptor.description;
                if constexpr (accepts_input_v<D>) {
                    if (direction == SchemaDirection::Input && descriptor.default_value_storage) {
                        if constexpr (Encodable<V, JsonValueWriter> && Decodable<V, JsonValueReader>
                                      && std::constructible_from<std::remove_cvref_t<V>, const V&>) {
                            auto value = mcp::encode(*descriptor.default_value_storage);
                            const auto path = member_path("$default", descriptor.name);
                            validate_descriptor_value(descriptor, mcp::decode<V>(value, path), path);
                            property["default"] = std::move(value);
                        } else {
                            throw std::logic_error("default value must be copyable and support JSON for property "
                                                   + descriptor.name);
                        }
                    }
                }
                const auto aliases = direction == SchemaDirection::Input
                    ? input_aliases(descriptor) : std::span<const std::string>{};
                if (!aliases.empty()) {
                    auto choices = Json::array({Json{{"required", Json::array({descriptor.name})}}});
                    for (const auto& alias : aliases) {
                        properties[alias] = property;
                        choices.push_back(Json{{"required", Json::array({alias})}});
                    }
                    if (!descriptor.required()) {
                        Json absent = {{"not", Json{{"anyOf", choices}}}};
                        choices.push_back(std::move(absent));
                    }
                    alias_groups.push_back(Json{{"oneOf", std::move(choices)}});
                }
                properties[descriptor.name] = std::move(property);
                const bool is_required = direction == SchemaDirection::Input
                    ? descriptor.required() : output_required(descriptor);
                if (is_required && aliases.empty()) required.push_back(descriptor.name);
            }
        }(), ...);
    }, descriptors);
    Json schema = {{"type", "object"}, {"properties", std::move(properties)},
                   {"required", std::move(required)}, {"additionalProperties", false}};
    if (!alias_groups.empty()) schema["allOf"] = std::move(alias_groups);
    return schema;
}

} // namespace detail

template<Reflected T>
struct codec<T> : detail::json_value_codec<T, detail::reflected_codec<T>> {
    static Json schema(SchemaDirection direction = detail::active_schema_direction) {
        return detail::object_schema(describe<T>(), direction);
    }
};

} // namespace mcp
