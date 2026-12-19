#include <fconf/core.hpp>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>

namespace {
using namespace fconf;
using namespace std::string_view_literals;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
    std::exit(EXIT_FAILURE); \
} } while (false)

template<class T>
const T& read(const node& n) {
    const auto* p = n.get_if<T>();
    CHECK(p);
    return *p;
}

bool fails(std::string_view text, format type, errc expected, limits lim = {}) {
    auto doc = parse(text, type, lim);
    return !doc && doc.error().code == expected;
}

void json_tests() {
    auto doc = parse(R"([-9223372036854775808,18446744073709551615,1.25e2,null,"\uD83D\uDE80"])",
                     format::json);
    CHECK(doc);
    const auto& a = read<node::array>(doc->root());
    CHECK(a.size() == 5);
    CHECK(read<std::int64_t>(a[0]) == (std::numeric_limits<std::int64_t>::min)());
    CHECK(read<std::uint64_t>(a[1]) == (std::numeric_limits<std::uint64_t>::max)());
    CHECK(read<double>(a[2]) == 125 && a[3].is_null());
    CHECK(read<std::string>(a[4]) == "\xf0\x9f\x9a\x80");
    for (auto s : {"-9223372036854775809", "18446744073709551616", "1e309", "1e-9999"})
        CHECK(fails(s, format::json, errc::out_of_range));
    for (auto s : {"", "[1,]", "false true", "01", "1.", "1e+", "NaN", "\"a\tb\"", R"("\q")"})
        CHECK(fails(s, format::json, errc::syntax));
    for (auto s : {R"("\ud800")", R"("\udc00")", R"("\ud800\u0041")", R"("\u0000")"})
        CHECK(fails(s, format::json, errc::invalid_encoding));

    auto dup = parse("{\"x\":1,\r\n  \"\\u0078\":2}", format::json);
    CHECK(!dup && dup.error().code == errc::duplicate_key);
    CHECK(dup.error().pos.line == 2 && dup.error().pos.column == 3);

    constexpr auto commented = "/* header */ { \"k\": [1,], // note\n }"sv;
    CHECK(fails(commented, format::json, errc::syntax));
    CHECK(parse(commented, format::jsonc));
    CHECK(fails("true /*", format::jsonc, errc::syntax));
}

void line_tests() {
    auto cfg = parse("[video.output] ; display\r\nwindow.size = [1920,1080]\r\n"
                     "color=#ff0000 # red\nname='a ; b'\ncode=00123", format::cfg);
    CHECK(cfg);
    const auto& video = read<node::object>(read<node::object>(cfg->root()).at("video"));
    const auto& out = read<node::object>(video.at("output"));
    const auto& window = read<node::object>(out.at("window"));
    CHECK(read<std::int64_t>(read<node::array>(window.at("size")).at(1)) == 1080);
    CHECK(read<std::string>(out.at("name")) == "a ; b");
    CHECK(read<std::string>(out.at("color")) == "#ff0000");
    CHECK(read<std::string>(out.at("code")) == "00123");
    for (auto s : {"a=1\na=2", "[a]\n[a]", "a=1\na.b=2", "a.b=2\na=1", "a={}\na.b=1"})
        CHECK(fails(s, format::ini, errc::duplicate_key));
    CHECK(fails("a..b=1", format::cfg, errc::syntax));
    CHECK(fails("a=1e9999", format::cfg, errc::out_of_range));

    auto env = parse("export FLAG=true\nHOME_COPY=${HOME}\nEMPTY=", format::env);
    CHECK(env);
    const auto& vars = read<node::object>(env->root());
    CHECK(read<bool>(vars.at("FLAG")));
    CHECK(read<std::string>(vars.at("HOME_COPY")) == "${HOME}");
    CHECK(read<std::string>(vars.at("EMPTY")).empty());
    for (auto s : {"[vars]", "1PORT=80", "a.b=3"})
        CHECK(fails(s, format::env, errc::syntax));
}

void toml_tests() {
    auto doc = parse("date=2024-02-29\n[[window]]\nwidth=0x780\n[[window]]\nwidth=800", format::toml);
    CHECK(doc);
    const auto& table = read<node::object>(doc->root());
    CHECK(read<temporal>(table.at("date")).kind == temporal_kind::date);
    const auto& windows = read<node::array>(table.at("window"));
    CHECK(windows.size() == 2);
    CHECK(read<std::int64_t>(read<node::object>(windows.front()).at("width")) == 1920);
    for (auto s : {"[!]", "a=[}", "a=1970-01-01 0 ", "a=1\na=2", "a=inf", "a=nan", "a=2023-02-29", R"(a="\u0000")"})
        CHECK(!parse(s, format::toml));

    // An array-of-tables entry, dotted parent and inline object all consume depth.
    constexpr auto nested = "[[a]]\nb.c={d.e=1}"sv;
    CHECK(parse(nested, format::toml, {.max_nodes = 7, .max_depth = 6}));
    CHECK(fails(nested, format::toml, errc::limit_exceeded, {.max_depth = 5}));
    CHECK(fails(nested, format::toml, errc::limit_exceeded, {.max_nodes = 6}));

    std::string dotted;
    for (int i = 0; i < 50'000; ++i) dotted += "t.";
    CHECK(!parse(dotted + "key=1", format::toml));
    CHECK(!parse("[" + dotted + "section]", format::toml));
}

void boundary_tests() {
    for (auto type : {format::toml, format::json, format::jsonc, format::ini, format::cfg, format::env}) {
        for (auto bytes : {"a\0b"sv, "\xc0\x80"sv, "\xe2\x82"sv, "\xed\xa0\x80"sv, "\xf4\x90\x80\x80"sv})
            CHECK(fails(bytes, type, errc::invalid_encoding));
        const auto text = type == format::json || type == format::jsonc
                        ? R"({"key":["text",2]})"sv : R"(key=["text",2])"sv;
        CHECK(parse(text, type, {.max_file_bytes = text.size(), .max_nodes = 4, .max_depth = 2,
                                 .max_container_size = 2, .max_key_bytes = 3, .max_string_bytes = 4}));
        CHECK(fails(text, type, errc::limit_exceeded, {.max_file_bytes = text.size() - 1}));
        CHECK(fails(text, type, errc::limit_exceeded, {.max_nodes = 3}));
        CHECK(fails(text, type, errc::limit_exceeded, {.max_depth = 1}));
        CHECK(fails(text, type, errc::limit_exceeded, {.max_container_size = 1}));
        CHECK(fails(text, type, errc::limit_exceeded, {.max_key_bytes = 2}));
        CHECK(fails(text, type, errc::limit_exceeded, {.max_string_bytes = 3}));
    }
    CHECK(!parse("{}\0BAD", format::json));
    constexpr auto bom = "\xef\xbb\xbf{}"sv;
    CHECK(parse(bom, format::json));
    CHECK(fails(bom, format::json, errc::limit_exceeded, {.max_file_bytes = 4}));
    CHECK(fails("\xef\xbb\xbf\xef\xbb\xbf{}", format::json, errc::invalid_encoding));
    CHECK(parse("{}", format::json, {.max_nodes = 1, .max_depth = 0, .max_container_size = 0}));
    CHECK(fails("{}", format::json, errc::limit_exceeded, {.max_nodes = 0}));
    CHECK(fails(std::string(50'000, '['), format::json, errc::limit_exceeded));
}
} // namespace

int main() {
    json_tests();
    line_tests();
    toml_tests();
    boundary_tests();
}
