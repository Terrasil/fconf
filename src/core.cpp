#include "internal.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <system_error>

namespace fconf {

std::string detail::segment(std::string_view key) {
    std::string out{"/"};
    for (char c : key) {
        if (c == '~') out += "~0";
        else if (c == '/') out += "~1";
        else out += c;
    }
    return out;
}

std::string error::describe() const {
    auto out = std::to_string(pos.line) + ":" + std::to_string(pos.column);
    if (!path.empty()) {
        out += ' ';
        // Keep user-provided key bytes out of terminal control sequences.
        constexpr char hex[] = "0123456789ABCDEF";
        for (unsigned char c : path) {
            if (c < 32 || c >= 127 || c == '\\') {
                out += "\\x";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else out += static_cast<char>(c);
        }
    }
    return out + ": " + message;
}

result<const node*> detail::lookup(const node& root, std::string_view dotted) {
    const node* cur = &root;
    if (dotted.empty()) return cur;
    std::string path;
    for (;;) {
        const auto i = dotted.find('.');
        const auto key = dotted.substr(0, i);
        path += segment(key);
        if (key.empty()) return std::unexpected(error{errc::invalid_value, cur->pos, "Empty path segment", path});
        if (auto obj = cur->get_if<node::object>()) {
            auto it = obj->find(key);
            if (it == obj->end()) return std::unexpected(error{errc::missing_key, cur->pos, "Missing key", path});
            cur = &it->second;
        } else if (auto a = cur->get_if<node::array>()) {
            std::size_t idx{};
            auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), idx);
            if (ec != std::errc{} || end != key.data() + key.size() || idx >= a->size())
                return std::unexpected(error{errc::out_of_range, cur->pos, "Invalid array index", path});
            cur = &(*a)[idx];
        } else {
            return std::unexpected(error{errc::type_mismatch, cur->pos, "Expected an object or array", path});
        }
        if (i == std::string_view::npos) return cur;
        dotted.remove_prefix(i + 1);
    }
}

namespace {
void check_utf8(std::string_view input) {
    position pos;
    for (std::size_t i = 0; i < input.size();) {
        auto byte = [&](std::size_t at) { return static_cast<unsigned char>(input[at]); };
        const auto c = byte(i);
        if (c < 128) {
            if (!c) detail::fail(errc::invalid_encoding, pos, "Embedded NUL");
            if (c == '\n' || c == '\r') {
                if (c != '\n' || i == 0 || input[i - 1] != '\r') ++pos.line;
                pos.column = 1;
            } else ++pos.column;
            ++i;
            continue;
        }
        const unsigned width = c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (c < 0xC2 || c > 0xF4 || input.size() - i < width)
            detail::fail(errc::invalid_encoding, pos, "Invalid UTF-8");
        const auto b = byte(i + 1);
        if ((c == 0xE0 && b < 0xA0) || (c == 0xED && b >= 0xA0) ||
            (c == 0xF0 && b < 0x90) || (c == 0xF4 && b >= 0x90))
            detail::fail(errc::invalid_encoding, pos, "Invalid UTF-8 code point");
        for (unsigned j = 1; j < width; ++j)
            if ((byte(i + j) & 0xC0) != 0x80)
                detail::fail(errc::invalid_encoding, pos, "Invalid UTF-8 continuation");
        pos.column += width;
        i += width;
    }
}

format detect(const std::filesystem::path& file) {
    const auto name = file.filename();
    const auto ext = name.extension();
    auto token = (ext.empty() ? name : ext).native();
    for (auto& ch : token)
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    using path = std::filesystem::path;
    if (token == path(".toml").native()) return format::toml;
    if (token == path(".json").native()) return format::json;
    if (token == path(".jsonc").native()) return format::jsonc;
    if (token == path(".cfg").native()) return format::cfg;
    if (token == path(".ini").native()) return format::ini;
    if (token == path(".env").native()) return format::env;
    return format::automatic;
}
} // namespace

result<document> parse(std::string_view text, format type, limits lim) {
    try {
        if (text.size() > lim.max_file_bytes)
            detail::fail(errc::limit_exceeded, {}, "Input exceeds the byte limit");
        if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
        if (text.starts_with("\xEF\xBB\xBF"))
            detail::fail(errc::invalid_encoding, {}, "Repeated UTF-8 BOM");
        check_utf8(text);
        lim.max_depth = std::min<std::size_t>(lim.max_depth, 64);
        detail::budget b{lim};
        switch (type) {
            case format::json:
            case format::jsonc:
                return result<document>(std::in_place, document::key{}, detail::parse_json(text, type == format::jsonc, b, {}, 0));
            case format::ini:
            case format::cfg:
            case format::env:
                return result<document>(std::in_place, document::key{}, detail::parse_ini(text, type == format::env, b));
            case format::toml:
                return result<document>(std::in_place, document::key{}, detail::parse_toml(text, b));
            default:
                detail::fail(errc::unsupported_format, {}, "Select an explicit input format");
        }
    } catch (error& e) {
        return std::unexpected(std::move(e));
    }
}

result<document> load_file(const std::filesystem::path& file, format type, limits lim) {
    if (file.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos)
        return std::unexpected(error{errc::io, {}, "NUL in file path"});
    if (type == format::automatic) type = detect(file);
    if (type == format::automatic)
        return std::unexpected(error{errc::unsupported_format, {}, "Unknown file extension"});
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::unexpected(error{errc::io, {}, "Cannot open configuration"});
    std::array<char, 16384> block;
    std::string text;
    for (;;) {
        const auto left = lim.max_file_bytes - text.size();
        const auto size = left >= block.size() ? block.size() : left + 1;
        in.read(block.data(), static_cast<std::streamsize>(size));
        const auto count = static_cast<std::size_t>(in.gcount());
        if (count > left)
            return std::unexpected(error{errc::limit_exceeded, {}, "File exceeds the byte limit"});
        if (in.bad() || (in.fail() && !in.eof()))
            return std::unexpected(error{errc::io, {}, "Cannot read configuration"});
        text.append(block.data(), count);
        if (in.eof()) break;
    }
    return parse(text, type, lim);
}

} // namespace fconf
