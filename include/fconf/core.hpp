#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace fconf {

enum class format { automatic, toml, json, jsonc, ini, cfg, env };

struct limits {
    std::size_t max_file_bytes = 4 * 1024 * 1024;
    std::size_t max_nodes = 100'000;
    std::size_t max_depth = 32; // Root is at depth zero. Hard ceiling is 64.
    std::size_t max_container_size = 32'768;
    std::size_t max_key_bytes = 512;
    std::size_t max_string_bytes = 1024 * 1024;
};

struct position {
    std::size_t line = 1;
    std::size_t column = 1;
};

enum class errc {
    io, unsupported_format, invalid_encoding, syntax, duplicate_key,
    limit_exceeded, missing_key, unknown_key, type_mismatch, out_of_range,
    invalid_value, validation, invalid_schema
};

struct error {
    errc code;
    position pos;
    std::string message;
    std::string path{}; // JSON Pointer, relative to the document root
    [[nodiscard]] std::string describe() const;
};

template<class T>
using result = std::expected<T, error>;

enum class temporal_kind { date, time, date_time, offset_date_time };
struct temporal {
    temporal_kind kind;
    std::string text;
};

struct node {
    using array = std::vector<node>;
    using object = std::map<std::string, node, std::less<>>;
    using storage = std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t,
                                 double, std::string, array, object, temporal>;
    storage value{};
    position pos{};

    template<class T>
    [[nodiscard]] const T* get_if() const & noexcept {
        return std::get_if<T>(&value);
    }
    template<class T> const T* get_if() const && = delete;
    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(value); }
};

template<class T> struct mapping;
template<class T> struct converter;
template<class T> struct enum_traits;
template<class T> [[nodiscard]] result<T> as(const node& n);

namespace detail {
    [[nodiscard]] std::string segment(std::string_view key);
    [[nodiscard]] inline std::unexpected<error> prepend(error e, std::string_view key) {
        e.path.insert(0, segment(key));
        return std::unexpected(std::move(e));
    }
    [[nodiscard]] inline std::unexpected<error> reject(const node& n, errc code, std::string message) {
        return std::unexpected(error{code, n.pos, std::move(message)});
    }
    [[nodiscard]] result<const node*> lookup(const node& root, std::string_view dotted);
}

class document {
    node data_;
    struct key { explicit key() = default; };
    friend result<document> parse(std::string_view, format, limits);
public:
    explicit document(key, node&& root) : data_(std::move(root)) {}
    [[nodiscard]] const node& root() const & noexcept { return data_; }
    const node& root() const && = delete;

    template<class T>
    [[nodiscard]] result<T> get(std::string_view dotted = {}) const {
        auto found = detail::lookup(data_, dotted);
        if (!found) return std::unexpected(std::move(found.error()));
        auto out = as<T>(**found);
        if (!out && !dotted.empty()) {
            std::string prefix;
            for (;;) {
                auto i = dotted.find('.');
                prefix += detail::segment(dotted.substr(0, i));
                if (i == std::string_view::npos) break;
                dotted.remove_prefix(i + 1);
            }
            out.error().path.insert(0, prefix);
        }
        return out;
    }

    template<class Schema>
    [[nodiscard]] result<void> apply(const Schema& fields) const;
};

[[nodiscard]] result<document> parse(std::string_view text, format type, limits lim = {});
// Preserve embedded NULs in literals so the encoding check can reject them.
template<std::size_t N>
[[nodiscard]] result<document> parse(const char (&buffer)[N], format type, limits lim = {}) {
    return parse(std::string_view{buffer, N - (buffer[N - 1] == '\0' ? 1u : 0u)}, type, lim);
}

[[nodiscard]] result<document> load_file(const std::filesystem::path& file,
                                         format type = format::automatic, limits lim = {});

template<class T>
[[nodiscard]] result<T> load(const std::filesystem::path& file,
                             format type = format::automatic, limits lim = {}) {
    auto doc = load_file(file, type, lim);
    if (!doc) return std::unexpected(std::move(doc.error()));
    return doc->get<T>();
}

template<class Schema>
[[nodiscard]] result<void> load_into(const std::filesystem::path& file, const Schema& fields,
                                     format type = format::automatic, limits lim = {}) {
    auto doc = load_file(file, type, lim);
    if (!doc) return std::unexpected(std::move(doc.error()));
    return doc->apply(fields);
}

} // namespace fconf
