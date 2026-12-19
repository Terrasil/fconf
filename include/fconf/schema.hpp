#pragma once

#include "core.hpp"
#include <algorithm>
#include <array>
#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>

namespace fconf {

template<std::size_t N>
struct fixed_string {
    char text[N];
    consteval fixed_string(const char (&s)[N]) { std::copy_n(s, N, text); }
    [[nodiscard]] constexpr std::string_view view() const { return {text, N - 1}; }
};

namespace detail {

template<fixed_string Name, fixed_string... Aliases>
struct names {
    static constexpr std::array keys{Name.view(), Aliases.view()...};
};

struct accept {
    constexpr bool operator()(const auto&) const noexcept { return true; }
};

template<class Names, bool Required, class Target, class T, class Check>
struct binding {
    using value_type = T;
    static constexpr auto keys = Names::keys;
    static constexpr bool required = Required;
    static constexpr bool is_group = false;
    static constexpr std::size_t leaves = 1;
    Target target;
    [[no_unique_address]] Check check;
};

template<bool Required, class Names, class T, class Check>
constexpr auto make_binding(T& ref, Check check) requires (!std::is_member_pointer_v<T>) {
    static_assert(!std::is_const_v<T> && !std::is_volatile_v<T>, "Bind a mutable object");
    static_assert(std::predicate<const Check&, const T&>, "Expected a predicate on const T&");
    static_assert(std::is_nothrow_move_assignable_v<T>,
                  "Direct bindings require noexcept move assignment. Otherwise use get<T>()");
    return binding<Names, Required, T*, T, Check>{std::addressof(ref), std::move(check)};
}

template<bool Required, class Names, class T, class C, class Check>
constexpr auto make_binding(T C::* ptr, Check check) {
    static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
                  "Bind a mutable data member");
    static_assert(std::predicate<const Check&, const T&>, "Expected a predicate on const T&");
    return binding<Names, Required, T C::*, T, Check>{ptr, std::move(check)};
}

template<bool Strict, class... Fields>
struct layout {
    static constexpr bool strict = Strict;
    static constexpr std::size_t leaves = (std::size_t{0} + ... + Fields::leaves);
    static constexpr auto index = [] consteval {
        std::array<std::string_view, (std::size_t{0} + ... + Fields::keys.size())> keys{};
        std::size_t i = 0;
        for (auto list : std::array<std::span<const std::string_view>, sizeof...(Fields)>{Fields::keys...})
            for (auto key : list) keys[i++] = key;
        std::ranges::sort(keys);
        return keys;
    }();
    static_assert(std::ranges::all_of(index, [](auto s) {
        return !s.empty() && s.find('\0') == s.npos;
    }), "Configuration keys and aliases must be nonempty and contain no NUL");
    static_assert(std::ranges::adjacent_find(index) == index.end(),
                  "Duplicate configuration key or alias in the same scope");
    std::tuple<Fields...> members;
};

template<bool Required, class Names, class Layout>
struct section {
    static constexpr auto keys = Names::keys;
    static constexpr bool required = Required;
    static constexpr bool is_group = true;
    static constexpr auto leaves = Layout::leaves;
    Layout children;
};

template<class F>
auto stage_field(const F& field);

template<class S>
auto stage(const S& layout) {
    return std::apply([](const auto&... f) {
        return std::tuple<decltype(stage_field(f))...>{};
    }, layout.members);
}

template<class F>
auto stage_field(const F& field) {
    if constexpr (F::is_group) return stage(field.children);
    else return std::optional<typename F::value_type>{};
}

struct direct {};

template<class Owner, class F>
auto& destination(Owner& owner, const F& field) {
    constexpr bool member = std::is_member_object_pointer_v<decltype(field.target)>;
    if constexpr (std::same_as<Owner, direct>) {
        static_assert(!member, "apply() needs variable references, use mapping<T> for member pointers");
        return *field.target;
    } else {
        static_assert(member, "mapping<T> needs data member pointers");
        return owner.*field.target;
    }
}

struct destination_range {
    const void* first;
    const void* last;
};

template<class Owner, class S, class Iterator>
bool collect(Owner& owner, const S& spec, Iterator& out) {
    [[maybe_unused]] auto add = [&]<class F>(const F& field) -> bool {
        if constexpr (F::is_group) return collect(owner, field.children, out);
        else {
            if (!field.target) return false;
            auto* p = std::addressof(destination(owner, field));
            *out++ = destination_range{p, p + 1};
            return true;
        }
    };
    return std::apply([&](const auto&... f) { return (add(f) && ...); }, spec.members);
}

template<class Owner, class S>
result<void> check_targets(Owner& owner, const S& spec, const node& root) {
    std::array<destination_range, S::leaves> pointers{};
    auto out = pointers.begin();
    if (!collect(owner, spec, out))
        return reject(root, errc::invalid_schema, "Null member pointer");
    if constexpr (S::leaves > 1) {
        std::ranges::sort(pointers, std::less<const void*>{}, &destination_range::first);
        for (std::size_t i = 1; i < pointers.size(); ++i)
            if (std::less<const void*>{}(pointers[i].first, pointers[i - 1].last))
                return reject(root, errc::invalid_schema, "Overlapping configuration destinations");
    }
    return {};
}

template<class S, class Pending>
result<void> prepare(const node& root, const S& spec, Pending& pending);

template<class F, class Slot>
result<void> prepare_one(const node& root, const node::object& obj, const F& field, Slot& slot) {
    const node* found = nullptr;
    auto key = F::keys.front();
    for (auto name : F::keys) {
        auto it = obj.find(name);
        if (it == obj.end()) continue;
        if (found) return prepend(error{errc::duplicate_key, it->second.pos,
                                       "Multiple names supplied for one field"}, name);
        found = &it->second;
        key = name;
    }
    if (!found) {
        if constexpr (F::required)
            return prepend(error{errc::missing_key, root.pos, "Required key is missing"}, key);
        return {};
    }
    if constexpr (F::is_group) {
        auto ok = prepare(*found, field.children, slot);
        if (!ok) return prepend(std::move(ok.error()), key);
    } else {
        auto converted = as<typename F::value_type>(*found);
        if (!converted) return prepend(std::move(converted.error()), key);
        if (!std::invoke(field.check, std::as_const(*converted)))
            return prepend(error{errc::validation, found->pos, "Field validation failed"}, key);
        slot.emplace(std::move(*converted));
    }
    return {};
}

template<class S, class Pending>
result<void> prepare(const node& root, const S& spec, Pending& pending) {
    auto obj = root.get_if<node::object>();
    if (!obj) return reject(root, errc::type_mismatch, "Expected a configuration group");
    if constexpr (S::strict) {
        for (const auto& [key, child] : *obj)
            if (!std::ranges::binary_search(S::index, std::string_view(key)))
                return prepend(error{errc::unknown_key, child.pos, "Unknown key"}, key);
    }
    result<void> ok{};
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (void)(... && (ok = prepare_one(root, *obj, std::get<I>(spec.members), std::get<I>(pending))));
    }(std::make_index_sequence<std::tuple_size_v<Pending>>{});
    return ok;
}

template<class Owner, class S, class Pending>
void commit(Owner& owner, const S& spec, Pending& pending) noexcept(std::same_as<Owner, direct>) {
    [[maybe_unused]] auto write = [&]<class F>(const F& f, auto& slot) {
        if constexpr (F::is_group) commit(owner, f.children, slot);
        else if (slot) {
            auto& target = destination(owner, f);
            if constexpr (std::same_as<Owner, direct>) {
                // Swapping unequal, non-propagating allocators would be undefined.
                static_assert(std::is_nothrow_move_assignable_v<typename F::value_type>);
            }
            target = std::move(*slot);
        }
    };
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (write(std::get<I>(spec.members), std::get<I>(pending)), ...);
    }(std::make_index_sequence<std::tuple_size_v<Pending>>{});
}

template<class Owner, class S>
result<void> populate(Owner& owner, const S& spec, const node& root) {
    if (auto ok = check_targets(owner, spec, root); !ok) return ok;
    auto pending = stage(spec);
    if (auto ok = prepare(root, spec, pending); !ok) return ok;
    commit(owner, spec, pending);
    return {};
}

} // namespace detail

template<fixed_string Key, fixed_string... Aliases, class Target, class Check = detail::accept>
[[nodiscard]] constexpr auto field(Target&& target, Check check = {}) {
    static_assert(std::is_lvalue_reference_v<Target> || std::is_member_object_pointer_v<Target>,
                  "A binding cannot point at a temporary");
    return detail::make_binding<false, detail::names<Key, Aliases...>>(
        std::forward<Target>(target), std::move(check));
}

template<fixed_string Key, fixed_string... Aliases, class Target, class Check = detail::accept>
[[nodiscard]] constexpr auto required(Target&& target, Check check = {}) {
    static_assert(std::is_lvalue_reference_v<Target> || std::is_member_object_pointer_v<Target>,
                  "A binding cannot point at a temporary");
    return detail::make_binding<true, detail::names<Key, Aliases...>>(
        std::forward<Target>(target), std::move(check));
}

template<class... Fields>
[[nodiscard]] constexpr auto schema(Fields... fields) {
    return detail::layout<true, Fields...>{{std::move(fields)...}};
}

template<class... Fields>
[[nodiscard]] constexpr auto allow_extra(detail::layout<true, Fields...> spec) {
    return detail::layout<false, Fields...>{std::move(spec.members)};
}

template<fixed_string Key, fixed_string... Aliases, class... Fields>
[[nodiscard]] constexpr auto group(Fields... fields) {
    auto children = schema(std::move(fields)...);
    return detail::section<true, detail::names<Key, Aliases...>, decltype(children)>{std::move(children)};
}

template<fixed_string Key, fixed_string... Aliases, class... Fields>
[[nodiscard]] constexpr auto optional_group(Fields... fields) {
    auto children = schema(std::move(fields)...);
    return detail::section<false, detail::names<Key, Aliases...>, decltype(children)>{std::move(children)};
}

template<class L, class H>
[[nodiscard]] constexpr auto range(L low, H high) {
    return [low, high](const auto& value) {
        using T = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::integral<L> && std::integral<H> && std::integral<T>)
            return std::cmp_less_equal(+low, +value) && std::cmp_less_equal(+value, +high);
        else return low <= value && value <= high;
    };
}

template<class Schema>
result<void> document::apply(const Schema& fields) const {
    detail::direct bindings;
    return detail::populate(bindings, fields, data_);
}

} // namespace fconf
