#pragma once

#include <fconf/core.hpp>

namespace fconf::detail {

[[noreturn]] inline void fail(errc code, position at, std::string message) {
    throw error{code, at, std::move(message)};
}

// Both readers validate their own escape syntax and pass a Unicode scalar here.
// The caller checks the decoded byte limit on each append.
template<class Append>
constexpr void append_utf8(std::uint32_t cp, const Append& append) {
    if (cp <= 0x7f) {
        append(static_cast<char>(cp));
        return;
    }
    if (cp <= 0x7ff) {
        append(static_cast<char>(0xc0 | (cp >> 6)));
    } else {
        if (cp <= 0xffff) {
            append(static_cast<char>(0xe0 | (cp >> 12)));
        } else {
            append(static_cast<char>(0xf0 | (cp >> 18)));
            append(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        }
        append(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
    }
    append(static_cast<char>(0x80 | (cp & 0x3f)));
}

struct budget {
    limits lim;
    std::size_t used = 0;
    void take(std::size_t depth, position pos) {
        if (depth > lim.max_depth || depth > 64)
            fail(errc::limit_exceeded, pos, "Maximum nesting depth exceeded");
        if (used >= lim.max_nodes)
            fail(errc::limit_exceeded, pos, "Maximum node count exceeded");
        ++used;
    }
};

node parse_json(std::string_view input, bool comments, budget& b, position start, std::size_t depth);
node parse_ini(std::string_view input, bool dotenv, budget& b);
node parse_toml(std::string_view input, budget& b);
node parse_toml_scalar(std::string_view text, position start);

} // namespace fconf::detail
