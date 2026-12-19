#include "internal.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <limits>
#include <system_error>

namespace fconf::detail {
namespace {

constexpr bool digit(char c) { return c >= '0' && c <= '9'; }

[[noreturn]] void invalid_time(position at) {
    fail(errc::syntax, at, "Invalid TOML date or time");
}

// All clock, calendar and UTC offset components have fixed width.
unsigned component(std::string_view digits, position at) {
    unsigned result{};
    for (char c : digits) {
        if (!digit(c)) invalid_time(at);
        result = result * 10u + static_cast<unsigned>(c - '0');
    }
    return result;
}

node read_temporal(std::string_view s, bool dated, position at) {
    temporal value{temporal_kind::time, {}};
    if (dated) {
        if (s.size() < 10 || s[4] != '-' || s[7] != '-') invalid_time(at);
        using namespace std::chrono;
        const year_month_day date{year{static_cast<int>(component(s.substr(0, 4), at))},
                                  month{component(s.substr(5, 2), at)}, day{component(s.substr(8, 2), at)}};
        if (!date.ok()) invalid_time(at);
        if (s.size() == 10) return {temporal{temporal_kind::date, std::string{s}}, at};
        if (s[10] != 'T' && s[10] != 't' && s[10] != ' ') invalid_time(at);
        value.kind = temporal_kind::date_time;
        value.text.reserve(35); // YYYY-MM-DDThh:mm:ss.fffffffff+hh:mm
        value.text.append(s.substr(0, 10));
        value.text += 'T';
        s.remove_prefix(11);
    }

    if (s.size() < 8 || s[2] != ':' || s[5] != ':' ||
        component(s.substr(0, 2), at) > 23 || component(s.substr(3, 2), at) > 59 ||
        component(s.substr(6, 2), at) > 59)
        invalid_time(at);
    value.text.append(s.substr(0, 8));
    s.remove_prefix(8);
    if (s.starts_with('.')) {
        s.remove_prefix(1);
        std::size_t count = 0;
        while (count < s.size() && digit(s[count])) ++count;
        if (count == 0) invalid_time(at);
        // Truncate excess precision to nanoseconds, without rounding.
        auto fraction = s.substr(0, (std::min)(count, std::size_t{9}));
        while (fraction.ends_with('0')) fraction.remove_suffix(1);
        if (!fraction.empty()) {
            value.text += '.';
            value.text.append(fraction);
        }
        s.remove_prefix(count);
    }

    if (!s.empty()) {
        if (!dated) invalid_time(at);
        value.kind = temporal_kind::offset_date_time;
        if (s == "Z" || s == "z" || s == "+00:00" || s == "-00:00") {
            value.text += 'Z';
        } else {
            if (s.size() != 6 || (s[0] != '+' && s[0] != '-') || s[3] != ':' ||
                component(s.substr(1, 2), at) > 23 || component(s.substr(4, 2), at) > 59)
                invalid_time(at);
            value.text.append(s);
        }
    }
    return {std::move(value), at};
}

constexpr bool radix_digit(char c, int radix) {
    if (digit(c)) return c - '0' < radix;
    return radix == 16 && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
}

[[noreturn]] void invalid_number(position at) {
    fail(errc::syntax, at, "Invalid TOML number");
}

// Consume a nonempty run. Every separator must have a digit on either side.
void digits(std::string_view& rest, int radix, position at, bool& separated) {
    if (rest.empty() || !radix_digit(rest.front(), radix)) invalid_number(at);
    rest.remove_prefix(1);
    while (!rest.empty()) {
        if (rest.front() == '_') {
            separated = true;
            rest.remove_prefix(1);
            if (rest.empty() || !radix_digit(rest.front(), radix)) invalid_number(at);
        } else if (!radix_digit(rest.front(), radix)) break;
        rest.remove_prefix(1);
    }
}

void optional_sign(std::string_view& rest) {
    if (rest.starts_with('+') || rest.starts_with('-')) rest.remove_prefix(1);
}

node read_number(std::string_view s, position at) {
    int radix = 10;
    if (s.starts_with("0x")) radix = 16;
    else if (s.starts_with("0o")) radix = 8;
    else if (s.starts_with("0b")) radix = 2;

    bool separated = false;
    bool real = false;
    if (radix != 10) s.remove_prefix(2);
    auto rest = s;
    if (radix == 10) {
        optional_sign(rest);
        if (rest == "inf" || rest == "nan")
            fail(errc::out_of_range, at, "Non-finite TOML number");
        if (rest.size() > 1 && rest[0] == '0' && (digit(rest[1]) || rest[1] == '_'))
            invalid_number(at);
        if (s.starts_with('+')) s.remove_prefix(1); // from_chars accepts only a leading minus.
    }
    digits(rest, radix, at, separated);
    if (radix == 10 && rest.starts_with('.')) {
        real = true;
        rest.remove_prefix(1);
        digits(rest, radix, at, separated);
    }
    if (radix == 10 && (rest.starts_with('e') || rest.starts_with('E'))) {
        real = true;
        rest.remove_prefix(1);
        optional_sign(rest);
        digits(rest, radix, at, separated);
    }
    if (!rest.empty()) invalid_number(at);

    std::string compact;
    if (separated) {
        compact.reserve(s.size());
        for (char c : s) if (c != '_') compact += c;
        s = compact;
    }
    const auto* end = s.data() + s.size();
    auto check = [&](std::from_chars_result result) {
        if (result.ec == std::errc::result_out_of_range)
            fail(errc::out_of_range, at, "TOML number outside representable range");
        if (result.ec != std::errc{} || result.ptr != end) invalid_number(at);
    };
    if (real) {
        double value{};
        check(std::from_chars(s.data(), end, value));
        // Inspect the exponent directly even when finite-math optimizations are enabled.
        static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8);
        constexpr std::uint64_t exponent = 0x7ff0000000000000ULL;
        if ((std::bit_cast<std::uint64_t>(value) & exponent) == exponent)
            fail(errc::out_of_range, at, "Non-finite TOML number");
        return {value, at};
    }
    std::int64_t value{};
    check(std::from_chars(s.data(), end, value, radix));
    return {value, at};
}

} // namespace

node parse_toml_scalar(std::string_view text, position start) {
    if (text.size() >= 3 && text[2] == ':') return read_temporal(text, false, start);
    // A minus in the fifth position may also belong to a decimal exponent.
    if (text.size() >= 5 && text[4] == '-' && digit(text[0]) && digit(text[1]) &&
        digit(text[2]) && digit(text[3]))
        return read_temporal(text, true, start);
    return read_number(text, start);
}

} // namespace fconf::detail
