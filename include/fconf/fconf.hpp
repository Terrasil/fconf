#pragma once

#include "schema.hpp"
#include <bit>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <list>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace fconf::detail {

template<class T>
result<T> integer(const node& n) {
    constexpr auto low = (std::numeric_limits<T>::lowest)();
    constexpr auto high = (std::numeric_limits<T>::max)();
    if (auto v = n.get_if<std::int64_t>()) {
        if constexpr (std::is_signed_v<T>) {
            if (*v >= low && *v <= high) return static_cast<T>(*v);
        } else {
            if (*v >= 0 && static_cast<std::uint64_t>(*v) <= high) return static_cast<T>(*v);
        }
    } else if (auto u = n.get_if<std::uint64_t>()) {
        if (*u <= static_cast<std::uint64_t>(high)) return static_cast<T>(*u);
    } else return reject(n, errc::type_mismatch, "Expected an integer");
    return reject(n, errc::out_of_range, "Integer outside destination range");
}

template<class T>
result<T> real(const node& n) {
    static_assert(std::numeric_limits<T>::radix == 2);
    if (auto d = n.get_if<double>()) {
        constexpr std::uint64_t exponent = 0x7ff0000000000000ULL;
        if ((std::bit_cast<std::uint64_t>(*d) & exponent) == exponent ||
            *d > (std::numeric_limits<T>::max)() || *d < (std::numeric_limits<T>::lowest)())
            return reject(n, errc::out_of_range, "Floating-point value outside destination range");
        const auto value = static_cast<T>(*d);
        if (value == 0 && *d != 0)
            return reject(n, errc::out_of_range, "Floating-point underflow");
        return value;
    }
    // Count significant bits without converting back from a potentially rounded float.
    std::uint64_t magnitude;
    bool negative = false;
    if (auto i = n.get_if<std::int64_t>()) {
        negative = *i < 0;
        magnitude = static_cast<std::uint64_t>(*i);
        if (negative) magnitude = std::uint64_t{0} - magnitude;
    } else if (auto u = n.get_if<std::uint64_t>()) magnitude = *u;
    else return reject(n, errc::type_mismatch, "Expected a number");
    if (magnitude && std::bit_width(magnitude) - std::countr_zero(magnitude) > std::numeric_limits<T>::digits)
        return reject(n, errc::out_of_range, "Integer would lose precision");
    auto value = static_cast<T>(magnitude);
    return negative ? -value : value;
}

template<class T>
consteval bool valid_enum() {
    constexpr auto& table = enum_traits<T>::values;
    for (auto i = std::begin(table); i != std::end(table); ++i) {
        if (std::string_view{i->first}.empty()) return false;
        for (auto j = std::begin(table); j != i; ++j)
            if (std::string_view{i->first} == std::string_view{j->first}) return false;
    }
    return std::size(table) != 0;
}

template<class T> struct decoder;

template<class T>
struct decoder<std::optional<T>> {
    static result<std::optional<T>> read(const node& n) {
        if (n.is_null()) return std::optional<T>{};
        auto value = as<T>(n);
        if (!value) return std::unexpected(std::move(value.error()));
        return std::optional<T>{std::in_place, std::move(*value)};
    }
};

template<class Rep, class Period>
struct decoder<std::chrono::duration<Rep, Period>> {
    using type = std::chrono::duration<Rep, Period>;
    static result<type> read(const node& n) {
        auto count = as<Rep>(n);
        if (!count) return std::unexpected(std::move(count.error()));
        return type{*count};
    }
};

template<class C>
struct sequence {
    static result<C> read(const node& n) {
        auto a = n.get_if<node::array>();
        if (!a) return reject(n, errc::type_mismatch, "Expected an array");
        C out;
        if constexpr (requires { out.reserve(a->size()); }) out.reserve(a->size());
        for (std::size_t i = 0; i < a->size(); ++i) {
            auto value = as<typename C::value_type>((*a)[i]);
            if (!value) return prepend(std::move(value.error()), std::to_string(i));
            if constexpr (requires { out.push_back(std::move(*value)); })
                out.push_back(std::move(*value));
            else if (!out.insert(std::move(*value)).second)
                return prepend(error{errc::duplicate_key, (*a)[i].pos, "Duplicate set element"}, std::to_string(i));
        }
        return out;
    }
};

template<class... A> struct decoder<std::vector<A...>> : sequence<std::vector<A...>> {};
template<class... A> struct decoder<std::deque<A...>> : sequence<std::deque<A...>> {};
template<class... A> struct decoder<std::list<A...>> : sequence<std::list<A...>> {};
template<class... A> struct decoder<std::set<A...>> : sequence<std::set<A...>> {};
template<class... A> struct decoder<std::unordered_set<A...>> : sequence<std::unordered_set<A...>> {};

template<class M>
struct dictionary {
    static result<M> read(const node& n) {
        static_assert(std::same_as<typename M::key_type, std::string>, "Object keys must be std::string");
        auto obj = n.get_if<node::object>();
        if (!obj) return reject(n, errc::type_mismatch, "Expected an object");
        M out;
        if constexpr (requires { out.reserve(obj->size()); }) out.reserve(obj->size());
        for (const auto& [key, child] : *obj) {
            auto value = as<typename M::mapped_type>(child);
            if (!value) return prepend(std::move(value.error()), key);
            if (!out.emplace(key, std::move(*value)).second)
                return prepend(error{errc::duplicate_key, child.pos, "Map key collision"}, key);
        }
        return out;
    }
};

template<class... A> struct decoder<std::map<A...>> : dictionary<std::map<A...>> {};
template<class... A> struct decoder<std::unordered_map<A...>> : dictionary<std::unordered_map<A...>> {};

template<class T, std::size_t N>
struct decoder<std::array<T, N>> {
    using type = std::array<T, N>;
    static result<type> read(const node& n) {
        auto a = n.get_if<node::array>();
        if (!a) return reject(n, errc::type_mismatch, "Expected an array");
        if (a->size() != N) return reject(n, errc::invalid_value, "Wrong fixed array length");
        if constexpr (std::default_initializable<T> && std::is_move_assignable_v<T>) {
            type out{};
            for (std::size_t i = 0; i < N; ++i) {
                auto value = as<T>((*a)[i]);
                if (!value) return prepend(std::move(value.error()), std::to_string(i));
                out[i] = std::move(*value);
            }
            return out;
        } else {
            std::array<std::optional<T>, N> tmp;
            for (std::size_t i = 0; i < N; ++i) {
                auto value = as<T>((*a)[i]);
                if (!value) return prepend(std::move(value.error()), std::to_string(i));
                tmp[i].emplace(std::move(*value));
            }
            return [&]<std::size_t... I>(std::index_sequence<I...>) {
                return type{std::move(*tmp[I])...};
            }(std::make_index_sequence<N>{});
        }
    }
};

template<class C, class... A>
struct product {
    static result<C> read(const node& n) {
        auto a = n.get_if<node::array>();
        if (!a) return reject(n, errc::type_mismatch, "Expected an array");
        if (a->size() != sizeof...(A)) return reject(n, errc::invalid_value, "Wrong tuple length");
        std::tuple<std::optional<A>...> tmp;
        [[maybe_unused]] auto fill = [&]<std::size_t I>() -> result<void> {
            auto item = as<std::tuple_element_t<I, C>>((*a)[I]);
            if (!item) return prepend(std::move(item.error()), std::to_string(I));
            std::get<I>(tmp).emplace(std::move(*item));
            return {};
        };
        return [&]<std::size_t... I>(std::index_sequence<I...>) -> result<C> {
            result<void> ok;
            (void)(... && (ok = fill.template operator()<I>()));
            if (!ok) return std::unexpected(std::move(ok.error()));
            return C{std::move(*std::get<I>(tmp))...};
        }(std::index_sequence_for<A...>{});
    }
};

template<class... A> struct decoder<std::tuple<A...>> : product<std::tuple<A...>, A...> {};
template<class A, class B> struct decoder<std::pair<A, B>> : product<std::pair<A, B>, A, B> {};

template<class... A>
struct decoder<std::variant<A...>> {
    using type = std::variant<A...>;
    static result<type> read(const node& n) {
        std::optional<type> out;
        auto attempt = [&]<std::size_t I>() {
            auto candidate = as<std::variant_alternative_t<I, type>>(n);
            if (!candidate) return true;
            if (out) return false;
            out.emplace(std::in_place_index<I>, std::move(*candidate));
            return true;
        };
        const bool unique = [&]<std::size_t... I>(std::index_sequence<I...>) {
            return (attempt.template operator()<I>() && ...);
        }(std::index_sequence_for<A...>{});
        if (!unique) return reject(n, errc::invalid_value, "Ambiguous variant alternatives");
        if (!out) return reject(n, errc::type_mismatch, "No matching variant alternative");
        return std::move(*out);
    }
};

} // namespace fconf::detail

namespace fconf {

template<class T>
result<T> as(const node& n) {
    using detail::reject;
    static_assert(std::same_as<T, std::remove_cvref_t<T>> && !std::is_pointer_v<T> &&
                  !std::same_as<T, std::string_view> && !std::same_as<T, std::u8string_view>,
                  "Request an owning value type");
    if constexpr (requires { converter<T>::decode(n); }) {
        static_assert(std::same_as<decltype(converter<T>::decode(n)), result<T>>,
                      "converter<T>::decode must return fconf::result<T>");
        return converter<T>::decode(n);
    } else if constexpr (requires { mapping<T>::fields; }) {
        T out{};
        auto ok = detail::populate(out, mapping<T>::fields, n);
        if (!ok) return std::unexpected(std::move(ok.error()));
        constexpr bool validates = requires { { mapping<T>::validate(std::as_const(out)) } -> std::same_as<bool>; };
        static_assert(validates || !requires { &mapping<T>::validate; },
                      "Expected static bool mapping<T>::validate(const T&)");
        if constexpr (validates) {
            if (!mapping<T>::validate(std::as_const(out)))
                return reject(n, errc::validation, "Object validation failed");
        }
        return out;
    } else if constexpr (std::same_as<T, node>) {
        return n;
    } else if constexpr (std::same_as<T, std::monostate> || std::same_as<T, std::nullptr_t>) {
        if (n.is_null()) return T{};
        return reject(n, errc::type_mismatch, "Expected null");
    } else if constexpr (std::same_as<T, bool> || std::same_as<T, std::string> || std::same_as<T, temporal>) {
        if (auto p = n.get_if<T>()) return *p;
        if constexpr (std::same_as<T, bool>) return reject(n, errc::type_mismatch, "Expected a boolean");
        if constexpr (std::same_as<T, temporal>) return reject(n, errc::type_mismatch, "Expected a TOML date or time");
        return reject(n, errc::type_mismatch, "Expected a string");
    } else if constexpr (std::same_as<T, std::u8string> || std::same_as<T, std::filesystem::path>) {
        auto s = n.get_if<std::string>();
        if (!s) return reject(n, errc::type_mismatch, "Expected a UTF-8 string");
        std::u8string utf8(s->size(), u8'\0');
        std::memcpy(utf8.data(), s->data(), s->size());
        if constexpr (std::same_as<T, std::u8string>) return utf8;
        else {
            try { return std::filesystem::path{utf8}; }
            catch (const std::filesystem::filesystem_error&) {
                return reject(n, errc::invalid_value, "Invalid native path");
            }
        }
    } else if constexpr (std::integral<T>) {
        return detail::integer<T>(n);
    } else if constexpr (std::floating_point<T>) {
        return detail::real<T>(n);
    } else if constexpr (std::is_enum_v<T> && requires { enum_traits<T>::values; }) {
        static_assert(detail::valid_enum<T>(), "Empty or duplicate enum label");
        auto s = n.get_if<std::string>();
        if (!s) return reject(n, errc::type_mismatch, "Expected an enum label");
        for (const auto& [name, value] : enum_traits<T>::values)
            if (std::string_view{name} == *s) return value;
        return reject(n, errc::invalid_value, "Unknown enum label");
    } else if constexpr (requires { detail::decoder<T>::read(n); }) {
        return detail::decoder<T>::read(n);
    } else {
        static_assert(!std::same_as<T, T>, "Define fconf::mapping<T>, enum_traits<T> or converter<T>");
    }
}

} // namespace fconf
