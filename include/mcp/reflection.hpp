#pragma once

#include <mcp/api.hpp>
#include <mcp/descriptor.hpp>

#include <concepts>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mcp {

// Explicit metadata, not language reflection: only these fields are exposed.
template <class T> struct reflect;

template <class... Ts> struct type_list {
    static constexpr std::size_t size = sizeof...(Ts);
    template <std::size_t I>
    using get = std::tuple_element_t<I, std::tuple<Ts...>>;
};

template <class List, class T> struct type_list_contains;

template <class... Ts, class T>
struct type_list_contains<type_list<Ts...>, T>
    : std::bool_constant<(std::is_same_v<Ts, T> || ...)> {};

template <class List, class T>
inline constexpr bool type_list_contains_v = type_list_contains<List, T>::value;

template <class List, class Fn> constexpr void for_each_type(Fn &&fn) {
    []<class... Ts>(type_list<Ts...>, auto &&visitor) {
        (visitor.template operator()<Ts>(), ...);
    }(List{}, std::forward<Fn>(fn));
}

template <class T> struct member_pointer_traits;

template <class T, class C> struct member_pointer_traits<T C::*> {
    using value_type = T;
    using model_type = C;
};

template <auto Member>
    requires std::is_member_object_pointer_v<decltype(Member)> &&
             (Member != nullptr)
struct member_accessor {
    using traits = member_pointer_traits<decltype(Member)>;
    using value_type = traits::value_type;
    using model_type = traits::model_type;
    static constexpr auto member = Member;

    template <class T>
        requires requires(T &&object) { std::forward<T>(object).*Member; }
    [[nodiscard]] static constexpr decltype(auto) get(T &&object) noexcept {
        return std::forward<T>(object).*Member;
    }
};

template <class Accessor>
concept FieldAccessor = requires(Accessor::model_type &object,
                                 const Accessor::model_type &constant) {
    typename Accessor::value_type;
    requires std::same_as<std::remove_cvref_t<decltype(Accessor::get(object))>,
                          std::remove_cvref_t<typename Accessor::value_type>>;
    requires std::same_as<
        std::remove_cvref_t<decltype(Accessor::get(constant))>,
        std::remove_cvref_t<typename Accessor::value_type>>;
    requires(!std::is_reference_v<decltype(Accessor::get(constant))> ||
             std::is_const_v<
                 std::remove_reference_t<decltype(Accessor::get(constant))>>);
};

template <class Provider>
concept IndexedReflectionProvider = requires {
    typename Provider::model_type;
    typename std::integral_constant<std::size_t, Provider::field_count>;
};

template <IndexedReflectionProvider Provider, std::size_t I>
    requires(I < Provider::field_count) &&
            requires(Provider::model_type &object) {
                Provider::template get<I>(object);
            }
struct indexed_accessor {
    using model_type = Provider::model_type;
    using value_type =
        std::remove_reference_t<decltype(Provider::template get<I>(
            std::declval<model_type &>()))>;
    static constexpr std::size_t index = I;

    template <class T>
        requires requires(T &&object) {
            Provider::template get<I>(std::forward<T>(object));
        }
    [[nodiscard]] static constexpr decltype(auto) get(T &&object) noexcept(
        noexcept(Provider::template get<I>(std::forward<T>(object)))) {
        return Provider::template get<I>(std::forward<T>(object));
    }
};

namespace detail {

template <class T>
using reflected_fields_t = std::remove_cvref_t<decltype(reflect<T>::fields)>;

template <class D, class = void> struct descriptor_accessor {};

template <class D>
struct descriptor_accessor<D, std::void_t<typename D::accessor_type>> {
    using type = D::accessor_type;
};

template <class D>
    requires(!requires { typename D::accessor_type; }) &&
            requires { typename member_accessor<D::member>; }
struct descriptor_accessor<D, void> {
    using type = member_accessor<D::member>;
};

template <class D> using descriptor_accessor_t = descriptor_accessor<D>::type;

template <class D, class T>
    requires requires(T &&object) {
        descriptor_accessor_t<D>::get(std::forward<T>(object));
    }
constexpr decltype(auto) access_field(T &&object) noexcept(
    noexcept(descriptor_accessor_t<D>::get(std::forward<T>(object)))) {
    return descriptor_accessor_t<D>::get(std::forward<T>(object));
}

template <class T, class D>
concept FieldFor = requires(T &object, const T &constant) {
    typename D::value_type;
    requires FieldAccessor<descriptor_accessor_t<D>>;
    requires std::same_as<
        std::remove_cvref_t<decltype(access_field<D>(object))>,
        std::remove_cvref_t<typename D::value_type>>;
    requires std::same_as<
        std::remove_cvref_t<decltype(access_field<D>(constant))>,
        std::remove_cvref_t<typename D::value_type>>;
};

template <class T, std::size_t... I>
consteval bool valid_fields(std::index_sequence<I...> /*unused*/) {
    return (FieldFor<T, std::remove_cvref_t<
                            std::tuple_element_t<I, reflected_fields_t<T>>>> &&
            ...);
}

template <class T>
concept ReflectedModel =
    requires { typename std::tuple_size<reflected_fields_t<T>>::type; } &&
    valid_fields<T>(
        std::make_index_sequence<std::tuple_size_v<reflected_fields_t<T>>>{});

template <class Tuple, std::size_t... I>
auto tuple_field_types(std::index_sequence<I...>)
    -> type_list<std::remove_cvref_t<std::tuple_element_t<I, Tuple>>...>;

template <auto Member, class Descriptor> consteval bool same_member() {
    if constexpr (requires { Descriptor::member; }) {
        if constexpr (std::same_as<
                          decltype(Member),
                          std::remove_cv_t<decltype(Descriptor::member)>>) {
            return Member == Descriptor::member;
        }
    }
    return false;
}

} // namespace detail

template <class T>
concept Reflected = detail::ReflectedModel<std::remove_cvref_t<T>>;

template <Reflected T> struct reflected_type_traits {
    using model_type = std::remove_cvref_t<T>;
    using tuple_type = detail::reflected_fields_t<model_type>;
    static constexpr std::size_t field_count = std::tuple_size_v<tuple_type>;
    using fields = decltype(detail::tuple_field_types<tuple_type>(
        std::make_index_sequence<field_count>{}));
};

template <Reflected T>
inline constexpr std::size_t field_count_v =
    reflected_type_traits<T>::field_count;

template <Reflected T> using field_list_t = reflected_type_traits<T>::fields;

template <Reflected T, std::size_t I>
    requires(I < field_count_v<T>)
using field_t = field_list_t<T>::template get<I>;

template <Reflected T, std::size_t I>
    requires(I < field_count_v<T>)
using field_value_t = field_t<T, I>::value_type;

template <Reflected T> [[nodiscard]] constexpr const auto &describe() noexcept {
    return reflect<std::remove_cvref_t<T>>::fields;
}

template <std::size_t I, Reflected T>
    requires(I < field_count_v<T>) && requires(T &&object) {
        detail::access_field<field_t<T, I>>(std::forward<T>(object));
    }
[[nodiscard]] constexpr decltype(auto)
get_field(T &&object MCP_LIFETIME_BOUND) noexcept(
    noexcept(detail::access_field<field_t<T, I>>(std::forward<T>(object)))) {
    return detail::access_field<field_t<T, I>>(std::forward<T>(object));
}

template <Reflected T, auto Member>
[[nodiscard]] consteval std::optional<std::size_t> find_field_index() {
    auto found = field_count_v<T>;
    std::size_t index = 0;
    for_each_type<field_list_t<T>>([&]<class Descriptor> {
        if (found == field_count_v<T> && detail::same_member<Member, Descriptor>()) {
            found = index;
        }
        ++index;
    });
    if (found == field_count_v<T>) {
        return std::nullopt;
    }
    return found;
}

namespace detail {

enum class field_access : unsigned char {
    input_output,
    input_only,
    output_only,
    ignored,
};

template <class Accessor> struct descriptor_member {};

template <class Accessor>
    requires requires {
        requires std::is_member_object_pointer_v<decltype(Accessor::member)>;
    }
struct descriptor_member<Accessor> {
    static constexpr auto member = Accessor::member;
    using traits = member_pointer_traits<std::remove_cv_t<decltype(member)>>;
};

} // namespace detail

template <FieldAccessor Accessor,
          detail::field_access Access = detail::field_access::input_output>
struct accessor_descriptor
    : detail::descriptor_member<Accessor>,
      detail::descriptor_metadata<typename Accessor::value_type,
                                  accessor_descriptor<Accessor, Access>> {
    using accessor_type = Accessor;
    using value_type = Accessor::value_type;
    using model_type = Accessor::model_type;

    static constexpr bool accepts_input =
        Access == detail::field_access::input_output ||
        Access == detail::field_access::input_only;
    static constexpr bool produces_output =
        Access == detail::field_access::input_output ||
        Access == detail::field_access::output_only;

    using metadata =
        detail::descriptor_metadata<value_type,
                                    accessor_descriptor<Accessor, Access>>;
    using metadata::metadata;

    [[nodiscard]] auto input_only() const & {
        return rebind<detail::field_access::input_only>(*this);
    }
    [[nodiscard]] auto input_only() && {
        return rebind<detail::field_access::input_only>(std::move(*this));
    }
    [[nodiscard]] auto output_only() const & {
        return rebind<detail::field_access::output_only>(*this);
    }
    [[nodiscard]] auto output_only() && {
        return rebind<detail::field_access::output_only>(std::move(*this));
    }
    [[nodiscard]] auto ignored() const & {
        return rebind<detail::field_access::ignored>(*this);
    }
    [[nodiscard]] auto ignored() && {
        return rebind<detail::field_access::ignored>(std::move(*this));
    }

  private:
    template <detail::field_access Other, class Self>
    static auto rebind(Self &&self) {
        accessor_descriptor<Accessor, Other> result{
            std::forward<Self>(self).name,
            std::forward<Self>(self).description,
            std::forward<Self>(self).default_value_storage,
            self.allow_omission,
        };
        result.constraints = std::forward<Self>(self).constraints;
        result.aliases = std::forward<Self>(self).aliases;
        return result;
    }
};

template <auto Member,
          detail::field_access Access = detail::field_access::input_output>
using field_descriptor = accessor_descriptor<member_accessor<Member>, Access>;

template <FieldAccessor Accessor>
[[nodiscard]] auto accessed_field(std::string_view name,
                                  std::string_view description = {}) {
    return accessor_descriptor<Accessor>{
        std::string(name),
        std::string(description),
    };
}

template <auto Member>
[[nodiscard]] auto field(std::string_view name,
                         std::string_view description = {}) {
    return mcp::accessed_field<member_accessor<Member>>(name, description);
}

template <IndexedReflectionProvider Provider, std::size_t I>
    requires FieldAccessor<indexed_accessor<Provider, I>>
[[nodiscard]] auto indexed_field(std::string_view name,
                                 std::string_view description = {}) {
    return mcp::accessed_field<indexed_accessor<Provider, I>>(name,
                                                              description);
}

template <IndexedReflectionProvider Provider, std::size_t I>
    requires FieldAccessor<indexed_accessor<Provider, I>> &&
             requires { std::string_view{Provider::template name<I>()}; }
[[nodiscard]] auto indexed_field() {
    return mcp::indexed_field<Provider, I>(Provider::template name<I>());
}

namespace detail {

template <class Provider, std::size_t... I>
consteval bool has_indexed_names(std::index_sequence<I...> /*unused*/) {
    return (requires { mcp::indexed_field<Provider, I>(); } && ...);
}

template <class Provider>
concept NamedIndexedProvider =
    IndexedReflectionProvider<Provider> &&
    has_indexed_names<Provider>(
        std::make_index_sequence<Provider::field_count>{});

} // namespace detail

template <detail::NamedIndexedProvider Provider>
[[nodiscard]] auto indexed_fields() {
    return []<std::size_t... I>(std::index_sequence<I...>) {
        return std::tuple{mcp::indexed_field<Provider, I>()...};
    }(std::make_index_sequence<Provider::field_count>{});
}

template <Reflected T, class Fn>
// Invoke the same visitor as an lvalue for each field.
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
constexpr void visit_fields(T &&object, Fn &&fn) {
    std::apply(
        [&](const auto &...descriptor) {
            // Accessors receive the value category of the model and access one
            // field.
            (std::invoke(fn, descriptor,
                         // NOLINTNEXTLINE(bugprone-use-after-move)
                         detail::access_field<
                             std::remove_cvref_t<decltype(descriptor)>>(
                             std::forward<T>(object))),
             ...);
        },
        describe<T>());
}

} // namespace mcp
