#include "internal.hpp"

#include <algorithm>
#include <bit>
#include <locale>
#include <sstream>

// Keep this private, bounded copy independent of the application's own toml++.
#define toml fconf_toml_vendor
#define TOML_ENABLE_FORMATTERS 0
#define TOML_MAX_NESTED_VALUES 64
#define TOML_FLOAT_CHARCONV 1
#include "../third_party/toml.hpp"
#undef toml

namespace fconf::detail {
namespace {

namespace vendor = ::fconf_toml_vendor;

position at(vendor::source_position start) noexcept {
    return {start.line, start.column};
}

template<class T>
temporal to_temporal(temporal_kind kind, const T& value) {
    std::ostringstream stream;
    stream.exceptions(std::ios_base::badbit | std::ios_base::failbit);
    stream.imbue(std::locale::classic());
    stream << value;
    return {kind, std::move(stream).str()};
}

node convert_toml(vendor::node& source, budget& b, std::size_t depth) {
    const auto pos = at(source.source().begin);
    b.take(depth, pos);

    if (auto* table = source.as_table()) {
        node::object fields;
        for (auto&& [key, child] : *table) {
            if (key.str().find('\0') != std::string_view::npos)
                fail(errc::invalid_encoding, at(key.source().begin), "NUL in TOML key");
            fields.emplace_hint(fields.end(), key.str(), convert_toml(child, b, depth + 1));
        }
        return {std::move(fields), pos};
    }
    if (auto* array = source.as_array()) {
        node::array elements;
        elements.reserve(array->size());
        for (auto& child : *array)
            elements.push_back(convert_toml(child, b, depth + 1));
        return {std::move(elements), pos};
    }
    if (auto* text = source.as_string()) {
        if (text->get().find('\0') != std::string::npos)
            fail(errc::invalid_encoding, pos, "NUL in TOML string");
        return {std::move(text->get()), pos};
    }
    if (const auto* integer = source.as_integer()) return {integer->get(), pos};
    if (const auto* floating = source.as_floating_point()) {
        // Check the IEEE 754 exponent directly, including in finite-math builds.
        constexpr std::uint64_t exponent = 0x7ff0000000000000ULL;
        if ((std::bit_cast<std::uint64_t>(floating->get()) & exponent) == exponent)
            fail(errc::out_of_range, pos, "Non-finite TOML number");
        return {floating->get(), pos};
    }
    if (const auto* boolean = source.as_boolean()) return {boolean->get(), pos};
    if (const auto* date = source.as_date())
        return {to_temporal(temporal_kind::date, date->get()), pos};
    if (const auto* time = source.as_time())
        return {to_temporal(temporal_kind::time, time->get()), pos};
    if (const auto* dt = source.as_date_time()) {
        const auto kind = dt->get().is_local() ? temporal_kind::date_time : temporal_kind::offset_date_time;
        return {to_temporal(kind, dt->get()), pos};
    }
    fail(errc::syntax, pos, "Unsupported TOML value");
}

} // namespace

node parse_toml(std::string_view input, budget& b) {
    const vendor::impl::fconf_limits bounds{
        (std::min)(b.lim.max_depth, std::size_t{64}),
        b.used >= b.lim.max_nodes ? 0 : b.lim.max_nodes - b.used,
        b.lim.max_container_size, b.lim.max_key_bytes, b.lim.max_string_bytes
    };
    try {
        vendor::table tree = vendor::impl::parser{
            vendor::impl::utf8_reader{input, std::string_view{}}, bounds
        };
        return convert_toml(tree, b, 0);
    } catch (const vendor::impl::fconf_limit_error& e) {
        fail(errc::limit_exceeded, at(e.where), "TOML input exceeds configured limits");
    } catch (const vendor::parse_error& e) {
        // Diagnostics supplied by toml++ can include the actual value or key.
        const auto pos = at(e.source().begin);
        auto reason = e.description();
        if (auto split = reason.find(": "); split != std::string_view::npos)
            reason.remove_prefix(split + 2);
        if (reason.starts_with("cannot redefine existing ") || reason.starts_with("cannot insert "))
            fail(errc::duplicate_key, pos, "Duplicate or conflicting TOML definition");
        if (reason.ends_with("is not representable in 64 bits"))
            fail(errc::out_of_range, pos, "TOML number is outside the supported range");
        if (reason.starts_with("exceeds length limit of "))
            fail(errc::limit_exceeded, pos, "TOML numeric token is too long");
        fail(errc::syntax, pos, "Invalid TOML syntax");
    }
}

} // namespace fconf::detail
