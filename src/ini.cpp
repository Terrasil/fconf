#include "internal.hpp"

#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace fconf::detail {
namespace {

constexpr bool blank(char c) { return c == ' ' || c == '\t'; }
constexpr bool comment(char c) { return c == '#' || c == ';'; }
constexpr bool digit(char c) { return c >= '0' && c <= '9'; }
constexpr bool letter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

constexpr std::string_view trim(std::string_view s) {
    while (!s.empty() && blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && blank(s.back())) s.remove_suffix(1);
    return s;
}

// Keep '#' in colors, URI fragments and quoted strings. Only a marker
// preceded by white space can introduce a comment after an assignment.
std::string_view value_text(std::string_view raw) {
    std::size_t i = 0;
    while (i < raw.size() && blank(raw[i])) ++i;
    if (i == raw.size()) return raw.substr(i);
    const auto first = i;
    const bool json = raw[i] == '"' || raw[i] == '[' || raw[i] == '{';
    if (raw[i] == '\'') {
        const auto close = raw.find('\'', i + 1);
        if (close == raw.npos) return raw.substr(i);
        i = close + 1;
    }
    bool quoted = false;
    for (; i < raw.size(); ++i) {
        const auto c = raw[i];
        if (quoted && c == '\\' && i + 1 < raw.size()) ++i;
        else if (json && c == '"') quoted = !quoted;
        else if (!quoted && comment(c) && i && blank(raw[i - 1])) break;
    }
    return trim(raw.substr(first, i - first));
}

// Classify a whole token before invoking the JSON number parser.
// Thus 123ms and 00123 stay text, but an overflowing integer is an error.
constexpr bool number_token(std::string_view s) {
    const auto digits = [&] {
        const auto before = s.size();
        while (!s.empty() && digit(s.front())) s.remove_prefix(1);
        return before != s.size();
    };
    if (s.starts_with('-')) s.remove_prefix(1);
    if (s.starts_with('0')) s.remove_prefix(1);
    else if (!digits()) return false;
    if (s.starts_with('.')) {
        s.remove_prefix(1);
        if (!digits()) return false;
    }
    if (s.starts_with('e') || s.starts_with('E')) {
        s.remove_prefix(1);
        if (s.starts_with('+') || s.starts_with('-')) s.remove_prefix(1);
        if (!digits()) return false;
    }
    return s.empty();
}

class ini_reader {
    struct scope {
        node* table;
        std::size_t depth;
    };

    budget& b;
    bool dotenv;
    node root{node::object{}, {}};
    scope section{&root, 0};
    // Addresses in std::map are stable. Keeping only addresses avoids
    // concatenating or retaining all the dotted paths of nested sections.
    std::set<const node*> declared;
    std::set<const node*> sealed;
    std::string_view row;
    std::size_t line = 1;

    position at(std::string_view part) const {
        return {line, 1 + static_cast<std::size_t>(part.data() - row.data())};
    }

    void check_key(std::string_view key) const {
        if (key.empty()) fail(errc::syntax, at(key), "Empty key segment");
        if (key.size() > b.lim.max_key_bytes)
            fail(errc::limit_exceeded, at(key), "Key length limit exceeded");
        for (std::size_t i = 0; i < key.size(); ++i) {
            const auto c = key[i];
            if (letter(c) || c == '_' || (digit(c) && (!dotenv || i != 0))) continue;
            if (!dotenv && (c == '-' || static_cast<unsigned char>(c) >= 0x80)) continue;
            fail(errc::syntax, at(key.substr(i)), "Invalid key character");
        }
    }

    void check_room(const node::object& table, position pos) const {
        if (table.size() >= b.lim.max_container_size)
            fail(errc::limit_exceeded, pos, "Table size limit exceeded");
    }

    scope descend(scope parent, std::string_view key) {
        auto& table = std::get<node::object>(parent.table->value);
        const auto pos = at(key);
        const auto depth = parent.depth + 1;
        auto it = table.find(key);
        if (it == table.end()) {
            check_room(table, pos);
            b.take(depth, pos);
            it = table.emplace(std::string(key), node{node::object{}, pos}).first;
        }
        node* child = &it->second;
        if (!std::holds_alternative<node::object>(child->value) || sealed.contains(child))
            fail(errc::duplicate_key, pos, "Section conflicts with an assigned value");
        return {child, depth};
    }

    node read_value(std::string_view raw, std::size_t depth) {
        auto text = value_text(raw);
        const auto pos = at(text);
        if (text.starts_with('"') || text.starts_with('[') || text.starts_with('{')
            || text == "true" || text == "false" || text == "null" || number_token(text))
            return parse_json(text, false, b, pos, depth);

        b.take(depth, pos);
        if (text.starts_with('\'')) {
            if (text.size() < 2 || text.find('\'', 1) != text.size() - 1)
                fail(errc::syntax, pos, "Malformed single-quoted string");
            text = text.substr(1, text.size() - 2);
        }
        if (text.size() > b.lim.max_string_bytes)
            fail(errc::limit_exceeded, pos, "String length limit exceeded");
        return {std::string(text), pos};
    }

    void assign(scope parent, std::string_view key, std::string_view raw) {
        auto& table = std::get<node::object>(parent.table->value);
        if (table.contains(key)) fail(errc::duplicate_key, at(key), "Duplicate key");
        check_room(table, at(key));
        auto value = read_value(raw, parent.depth + 1);
        auto it = table.emplace(std::string(key), std::move(value)).first;
        if (std::holds_alternative<node::object>(it->second.value))
            sealed.insert(&it->second);
    }

    void read_line() {
        for (std::size_t i = 0; i < row.size(); ++i) {
            const auto c = static_cast<unsigned char>(row[i]);
            if ((c < 0x20 && c != '\t') || c == 0x7f)
                fail(errc::syntax, {line, i + 1}, "Unexpected control character");
        }
        auto text = trim(row);
        if (text.empty() || comment(text.front())) return;
        const bool header = text.starts_with('[');
        std::string_view path, raw;
        if (header) {
            if (dotenv) fail(errc::syntax, at(text), "Sections are invalid in .env files");
            const auto close = text.find(']');
            if (close == text.npos) fail(errc::syntax, at(text), "Unclosed section");
            const auto tail = text.substr(close + 1);
            const auto marker = tail.find_first_not_of(" \t");
            if (marker != tail.npos && (marker == 0 || !comment(tail[marker])))
                fail(errc::syntax, at(tail), "Unexpected text after section");
            path = text.substr(1, close - 1);
        } else {
            if (dotenv && (text.starts_with("export ") || text.starts_with("export\t"))) {
                const auto rest = trim(text.substr(7));
                if (!rest.starts_with('=')) text = rest;
            }
            const auto eq = text.find('=');
            if (eq == text.npos) fail(errc::syntax, at(text), "Expected an assignment");
            path = text.substr(0, eq);
            raw = text.substr(eq + 1);
        }

        scope cursor = header ? scope{&root, 0} : section;
        for (;;) {
            const auto dot = dotenv ? path.npos : path.find('.');
            const auto part = trim(path.substr(0, dot));
            check_key(part);
            if (!header && dot == path.npos) return assign(cursor, part, raw);
            cursor = descend(cursor, part);
            if (dot == path.npos) break;
            path.remove_prefix(dot + 1);
        }
        if (!declared.insert(cursor.table).second)
            fail(errc::duplicate_key, at(text), "Duplicate section");
        section = cursor;
    }

public:
    ini_reader(budget& limits, bool env) : b(limits), dotenv(env) {}

    node read(std::string_view input) {
        b.take(0, root.pos);
        while (!input.empty()) {
            const auto end = input.find('\n');
            row = input.substr(0, end);
            if (end != input.npos && row.ends_with('\r')) row.remove_suffix(1);
            read_line();
            if (end == input.npos) break;
            input.remove_prefix(end + 1);
            ++line;
        }
        return std::move(root);
    }
};

} // namespace

node parse_ini(std::string_view input, bool dotenv, budget& b) {
    return ini_reader(b, dotenv).read(input);
}

} // namespace fconf::detail
