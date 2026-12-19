#include "internal.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace fconf::detail {
namespace {

class json_reader {
    std::string_view input;
    bool jsonc;
    budget& bounds;
    position pos;
    std::size_t offset = 0;

    [[nodiscard]] bool done() const { return offset == input.size(); }
    [[nodiscard]] char peek() const { return done() ? '\0' : input[offset]; }

    char next() {
        if (done()) fail(errc::syntax, pos, "unexpected end of JSON input");
        const char ch = input[offset++];
        if (ch == '\0') fail(errc::invalid_encoding, pos, "embedded NUL");
        if (ch == '\r' || ch == '\n') {
            if (ch != '\n' || offset < 2 || input[offset - 2] != '\r') ++pos.line;
            pos.column = 1;
        } else {
            ++pos.column;
        }
        return ch;
    }

    bool accept(char ch) {
        if (peek() != ch) return false;
        next();
        return true;
    }

    void skip() {
        for (;;) {
            while (peek() == ' ' || peek() == '\t' || peek() == '\r' || peek() == '\n') next();
            if (!jsonc || peek() != '/') return;
            const auto start = pos;
            next();
            if (accept('/')) {
                while (!done() && peek() != '\r' && peek() != '\n') next();
            } else if (accept('*')) {
                do {
                    if (done()) fail(errc::syntax, start, "unterminated block comment");
                } while (next() != '*' || !accept('/'));
            } else {
                fail(errc::syntax, start, "invalid comment");
            }
        }
    }

    std::uint32_t hex_quad() {
        std::uint32_t value = 0;
        for (int i = 0; i != 4; ++i) {
            const char ch = peek();
            value <<= 4;
            if (ch >= '0' && ch <= '9') value |= static_cast<std::uint32_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') value |= static_cast<std::uint32_t>(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') value |= static_cast<std::uint32_t>(ch - 'A' + 10);
            else fail(errc::syntax, pos, "expected a hexadecimal escape digit");
            next();
        }
        return value;
    }

    std::uint32_t code_point(position start) {
        const auto first = hex_quad();
        if (first == 0) fail(errc::invalid_encoding, start, "escaped NUL");
        if (first < 0xd800 || first > 0xdfff) return first;
        if (first > 0xdbff || !accept('\\') || !accept('u'))
            fail(errc::invalid_encoding, start, "unpaired Unicode surrogate");
        const auto second = hex_quad();
        if (second < 0xdc00 || second > 0xdfff)
            fail(errc::invalid_encoding, start, "invalid Unicode surrogate pair");
        return 0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00);
    }

    // The common input check has already validated unescaped UTF-8 bytes.
    std::string quoted(std::size_t limit) {
        const auto start = pos;
        if (!accept('"')) fail(errc::syntax, start, "expected a quoted JSON key");
        std::string out;
        const auto append = [&](char ch) {
            if (out.size() >= limit) fail(errc::limit_exceeded, start, "JSON string or key is too long");
            out.push_back(ch);
        };
        while (!accept('"')) {
            if (done()) fail(errc::syntax, start, "unterminated JSON string");
            if (static_cast<unsigned char>(peek()) < 0x20)
                fail(errc::syntax, pos, "unescaped control character in JSON string");
            const auto at = pos;
            if (!accept('\\')) {
                append(next());
                continue;
            }
            switch (next()) {
                case '"': append('"'); break;
                case '\\': append('\\'); break;
                case '/': append('/'); break;
                case 'b': append('\b'); break;
                case 'f': append('\f'); break;
                case 'n': append('\n'); break;
                case 'r': append('\r'); break;
                case 't': append('\t'); break;
                case 'u': {
                    const auto cp = code_point(at);
                    if (cp <= 0x7f) {
                        append(static_cast<char>(cp));
                    } else {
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
                    break;
                }
                default: fail(errc::syntax, at, "invalid JSON string escape");
            }
        }
        return out;
    }

    [[nodiscard]] bool digit() const { return peek() >= '0' && peek() <= '9'; }

    void digits() {
        if (!digit()) fail(errc::syntax, pos, "expected a decimal digit");
        do { next(); } while (digit());
    }

    node number() {
        const auto start = pos;
        const auto* begin = input.data() + offset;
        const bool negative = accept('-');
        if (accept('0')) {
            if (digit()) fail(errc::syntax, pos, "leading zero in JSON number");
        } else {
            digits();
        }
        bool real = accept('.');
        if (real) digits();
        if (accept('e') || accept('E')) {
            real = true;
            if (!accept('+')) accept('-');
            digits();
        }

        const auto* end = input.data() + offset;
        const auto convert = [&](auto& value) {
            const auto [ptr, ec] = std::from_chars(begin, end, value);
            if (ec != std::errc{} || ptr != end)
                fail(errc::out_of_range, start, "JSON number is out of range");
        };
        if (real) {
            double value{};
            convert(value);
            if (!std::isfinite(value)) fail(errc::out_of_range, start, "non-finite JSON number");
            return {value, start};
        }
        if (negative) {
            std::int64_t value{};
            convert(value);
            return {value, start};
        }
        std::uint64_t value{};
        convert(value);
        if (value <= static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()))
            return {static_cast<std::int64_t>(value), start};
        return {value, start};
    }

    void literal(std::string_view expected) {
        for (char ch : expected)
            if (!accept(ch)) fail(errc::syntax, pos, "invalid JSON literal");
    }

    template<class Container>
    node container(char closing, std::size_t depth) {
        const auto start = pos;
        next();
        Container values;
        skip();
        if (accept(closing)) return {std::move(values), start};
        for (;;) {
            if (values.size() >= bounds.lim.max_container_size)
                fail(errc::limit_exceeded, pos, "too many JSON entries");
            if constexpr (std::is_same_v<Container, node::object>) {
                const auto key_pos = pos;
                auto key = quoted(bounds.lim.max_key_bytes);
                auto [it, inserted] = values.try_emplace(std::move(key));
                if (!inserted) fail(errc::duplicate_key, key_pos, "duplicate JSON key");
                skip();
                if (!accept(':')) fail(errc::syntax, pos, "expected ':' after JSON key");
                skip();
                it->second = read(depth + 1);
            } else {
                values.push_back(read(depth + 1));
            }
            skip();
            if (accept(closing)) break;
            if (!accept(',')) fail(errc::syntax, pos, "expected a comma or closing delimiter");
            skip();
            if (jsonc && accept(closing)) break;
        }
        return {std::move(values), start};
    }

    node read(std::size_t depth) {
        const auto start = pos;
        bounds.take(depth, start);
        switch (peek()) {
            case '{': return container<node::object>('}', depth);
            case '[': return container<node::array>(']', depth);
            case '"': return {quoted(bounds.lim.max_string_bytes), start};
            case 't': literal("true"); return {true, start};
            case 'f': literal("false"); return {false, start};
            case 'n': literal("null"); return {nullptr, start};
            default:
                if (peek() == '-' || digit()) return number();
                fail(errc::syntax, pos, "expected a JSON value");
        }
    }

public:
    json_reader(std::string_view text, bool comments, budget& b, position start)
        : input(text), jsonc(comments), bounds(b), pos(start) {}

    node parse(std::size_t depth) {
        skip();
        node result = read(depth);
        skip();
        if (!done()) fail(errc::syntax, pos, "unexpected data after JSON value");
        return result;
    }
};

} // namespace

node parse_json(std::string_view input, bool comments, budget& b, position start, std::size_t depth) {
    return json_reader(input, comments, b, start).parse(depth);
}

} // namespace fconf::detail
