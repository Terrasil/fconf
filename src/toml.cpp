#include "internal.hpp"

namespace fconf::detail {
namespace {

constexpr bool bare(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

constexpr bool blank(char c) noexcept { return c == ' ' || c == '\t'; }
constexpr bool line_break(char c) noexcept { return c == '\r' || c == '\n'; }
constexpr bool control(char c) noexcept {
    return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == '\x7f';
}

// Only tables that can still be extended need declaration state. An ordinary
// value (including an inline table) has no entry and is closed to further keys.
enum class declaration { implicit, dotted, header, array };
struct table_state {
    declaration kind = declaration::implicit;
    std::map<std::string, table_state, std::less<>> children;
};

struct scope {
    node::object* entries;
    table_state* state;
    std::size_t depth;
};

class toml_reader {
    std::string_view input;
    budget& bounds;
    std::size_t offset = 0;
    position pos{};

    [[nodiscard]] bool done() const noexcept { return offset == input.size(); }
    [[nodiscard]] char peek() const noexcept { return done() ? '\0' : input[offset]; }
    [[nodiscard]] bool starts(std::string_view token) const noexcept {
        return input.substr(offset).starts_with(token);
    }
    void advance(std::size_t n = 1) noexcept {
        offset += n;
        pos.column += n;
    }
    bool take(char c) noexcept {
        if (peek() != c) return false;
        advance();
        return true;
    }
    void expect(char c, const char* message) {
        if (!take(c)) fail(errc::syntax, pos, message);
    }
    void spaces() noexcept {
        while (blank(peek())) advance();
    }
    bool newline() {
        if (!line_break(peek())) return false;
        if (peek() == '\r' && !starts("\r\n"))
            fail(errc::syntax, pos, "Expected LF after CR");
        offset += peek() == '\r' ? 2 : 1;
        ++pos.line;
        pos.column = 1;
        return true;
    }
    void comment() {
        if (!take('#')) return;
        while (!done() && !line_break(peek())) {
            if (control(peek())) fail(errc::syntax, pos, "Control character in TOML comment");
            advance();
        }
    }
    void skip_lines() {
        do {
            spaces();
            comment();
        } while (newline());
    }

    // Decode one TOML Unicode scalar. Surrogate pairs are not TOML escapes.
    std::uint32_t unicode(unsigned count, position begin) {
        std::uint32_t cp = 0;
        for (unsigned i = 0; i < count; ++i) {
            const char c = peek();
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= static_cast<std::uint32_t>(c - 'A' + 10);
            else fail(errc::syntax, pos, "Expected a hexadecimal digit in TOML escape");
            advance();
        }
        if (!cp || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            fail(errc::invalid_encoding, begin, "Invalid or zero Unicode scalar in TOML");
        return cp;
    }

    std::string quoted(bool key) {
        const auto start = pos;
        const auto limit = key ? bounds.lim.max_key_bytes : bounds.lim.max_string_bytes;
        const char quote = peek();
        advance();
        const bool multi = starts(quote == '"' ? "\"\"" : "''");
        if (multi) {
            if (key) fail(errc::syntax, start, "Multiline TOML key");
            advance(2);
            newline();
        }
        std::string out;
        const auto append = [&](char ch) {
            if (out.size() >= limit) fail(errc::limit_exceeded, start, "TOML string or key too long");
            out += ch;
        };
        while (!done()) {
            if (take(quote)) {
                if (!multi) return out;
                if (take(quote)) {
                    if (take(quote)) {
                        // Four or five quotes include one or two literal quotes.
                        if (take(quote)) append(quote);
                        if (take(quote)) append(quote);
                        return out;
                    }
                    append(quote);
                }
                append(quote);
                continue;
            }
            if (multi && newline()) {
                append('\n');
                continue;
            }
            if (control(peek())) fail(errc::syntax, pos, "Control character in TOML string");
            if (quote == '\'' || peek() != '\\') {
                append(peek());
                advance();
                continue;
            }
            const auto escape = pos;
            advance();
            if (multi && (blank(peek()) || line_break(peek()))) {
                spaces();
                if (!newline()) fail(errc::syntax, escape, "Expected newline after TOML continuation");
                do { spaces(); } while (newline());
                continue;
            }
            if (done()) break;
            const char code = peek();
            advance();
            switch (code) {
                case '"': case '\\': append(code); break;
                case 'b': append('\b'); break;
                case 't': append('\t'); break;
                case 'n': append('\n'); break;
                case 'f': append('\f'); break;
                case 'r': append('\r'); break;
                case 'u': append_utf8(unicode(4, escape), append); break;
                case 'U': append_utf8(unicode(8, escape), append); break;
                default: fail(errc::syntax, escape, "Unknown TOML escape");
            }
        }
        fail(errc::syntax, start, "Unterminated TOML string");
    }

    std::string key_part() {
        if (peek() == '"' || peek() == '\'') return quoted(true);
        const auto at = pos;
        const auto begin = offset;
        while (bare(peek())) advance();
        if (offset == begin) fail(errc::syntax, pos, "Expected TOML key");
        if (offset - begin > bounds.lim.max_key_bytes)
            fail(errc::limit_exceeded, at, "TOML key too long");
        return std::string(input.substr(begin, offset - begin));
    }

    void room(std::size_t count, position where) const {
        if (count >= bounds.lim.max_container_size)
            fail(errc::limit_exceeded, where, "Too many entries in TOML container");
    }

    [[noreturn]] static void conflict(position where) {
        fail(errc::duplicate_key, where, "Duplicate or conflicting TOML definition");
    }

    scope descend(scope parent, std::string name, position start, declaration kind) {
        auto& children = parent.state->children;
        auto at = parent.entries->find(name);
        auto state = children.end();
        const auto depth = parent.depth + 1;
        if (at == parent.entries->end()) {
            room(parent.entries->size(), start);
            bounds.take(depth, start);
            at = parent.entries->try_emplace(std::move(name)).first;
            auto& child = at->second;
            child.pos = start;
            if (kind == declaration::array) child.value.emplace<node::array>();
            else child.value.emplace<node::object>();
            state = children.try_emplace(at->first).first;
            state->second.kind = kind;
        } else {
            state = children.find(name);
            if (state == children.end()) conflict(start);
            auto& previous = state->second.kind;
            if (kind == declaration::header) {
                if (previous != declaration::implicit) conflict(start);
                previous = kind;
                at->second.pos = start;
            } else if (kind == declaration::dotted) {
                if (previous != declaration::implicit && previous != declaration::dotted) conflict(start);
                previous = kind;
            } else if (kind == declaration::array && previous != kind) conflict(start);
        }

        auto& status = state->second;
        if (status.kind == declaration::array) {
            auto& values = std::get<node::array>(at->second.value);
            if (kind == declaration::array) {
                room(values.size(), start);
                bounds.take(depth + 1, start);
                // Only the most recent array element can be extended.
                status.children.clear();
                auto& element = values.emplace_back();
                element.value.emplace<node::object>();
                element.pos = start;
            }
            return {&std::get<node::object>(values.back().value), &status, depth + 1};
        }
        return {&std::get<node::object>(at->second.value), &status, depth};
    }

    // Dotted paths are iterative. No unbounded vector of key fragments is built.
    scope statement(scope base, bool header) {
        const auto begin = pos;
        if (header) advance();
        const bool sequence = header && take('[');
        scope current = base;
        for (;;) {
            spaces();
            const auto at = pos;
            auto key = key_part();
            spaces();
            if (take('.')) {
                current = descend(current, std::move(key), at,
                                  header ? declaration::implicit : declaration::dotted);
                continue;
            }
            if (header) {
                expect(']', "Unclosed TOML table header");
                if (sequence) expect(']', "Unclosed TOML array of tables header");
                return descend(current, std::move(key), begin,
                               sequence ? declaration::array : declaration::header);
            }
            expect('=', "Expected '=' after TOML key");
            spaces();
            auto hint = current.entries->lower_bound(key);
            if (hint != current.entries->end() && hint->first == key) conflict(at);
            room(current.entries->size(), at);
            auto val = value(current.depth + 1);
            current.entries->emplace_hint(hint, std::move(key), std::move(val));
            return base;
        }
    }

    node array(position start, std::size_t depth) {
        advance();
        node::array values;
        skip_lines();
        while (!take(']')) {
            room(values.size(), pos);
            values.push_back(value(depth + 1));
            skip_lines();
            if (take(']')) break;
            expect(',', "Expected ',' or ']' in TOML array");
            skip_lines();
        }
        return {std::move(values), start};
    }

    node inline_table(position start, std::size_t depth) {
        advance();
        node::object obj;
        table_state local;
        spaces();
        if (!take('}')) {
            for (;;) {
                statement({&obj, &local, depth}, false);
                spaces();
                if (take('}')) break;
                expect(',', "Expected ',' or '}' in TOML inline table");
            }
        }
        return {std::move(obj), start};
    }

    node value(std::size_t depth) {
        const auto start = pos;
        bounds.take(depth, start);
        if (peek() == '"' || peek() == '\'') return {quoted(false), start};
        if (peek() == '[') return array(start, depth);
        if (peek() == '{') return inline_table(start, depth);

        const auto begin = offset;
        while (!done()) {
            const char c = peek();
            if (c == ' ' && offset - begin == 10 && input[begin + 4] == '-' && input[begin + 7] == '-' &&
                offset + 1 < input.size() && input[offset + 1] >= '0' && input[offset + 1] <= '9') {
                advance();
                continue;
            }
            if (blank(c) || line_break(c) || c == '#' || c == ',' || c == ']' || c == '}') break;
            advance();
        }
        const auto token = input.substr(begin, offset - begin);
        if (token.empty()) fail(errc::syntax, start, "Expected TOML value");
        if (token == "true") return {true, start};
        if (token == "false") return {false, start};
        return parse_toml_scalar(token, start);
    }

public:
    toml_reader(std::string_view text, budget& b) : input(text), bounds(b) {}

    node read() {
        bounds.take(0, pos);
        node::object data;
        table_state state;
        const scope root{&data, &state, 0};
        scope active = root;
        skip_lines();
        while (!done()) {
            if (peek() == '[') active = statement(root, true);
            else statement(active, false);
            spaces();
            comment();
            if (!done() && !newline()) fail(errc::syntax, pos, "Expected end of TOML line");
            skip_lines();
        }
        return {std::move(data), {}};
    }
};

} // namespace

node parse_toml(std::string_view input, budget& b) {
    return toml_reader{input, b}.read();
}

} // namespace fconf::detail
