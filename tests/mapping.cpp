#include <fconf/fconf.hpp>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

namespace fc = fconf;
using namespace std::string_literals;
using namespace std::chrono_literals;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
    std::exit(EXIT_FAILURE); \
} } while (false)

enum class Backend { vulkan, opengl };
struct Size {
    std::uint16_t w = 1280, h = 720;
};
struct Port {
    explicit Port(std::uint16_t v) : value(v) {}
    std::uint16_t value;
};
struct Settings {
    Size size;
    Backend api = Backend::vulkan;
    std::vector<Port> ports;
    std::chrono::milliseconds timeout{500};
};

template<> struct fc::enum_traits<Backend> {
    static constexpr std::array values{
        std::pair{"vulkan", Backend::vulkan},
        std::pair{"opengl", Backend::opengl}
    };
};

template<> struct fc::converter<Port> {
    static fc::result<Port> decode(const fc::node& n) {
        auto number = fc::as<std::uint16_t>(n);
        if (!number) return std::unexpected(std::move(number.error()));
        if (*number == 0) return std::unexpected(fc::error{fc::errc::invalid_value, n.pos, "Port zero"});
        return Port{*number};
    }
};

template<> struct fc::mapping<Size> {
    static constexpr auto fields = fc::schema(
        fc::required<"width", "w">(&Size::w, fc::range(320, 16384)),
        fc::field<"height", "h">(&Size::h, fc::range(240, 16384))
    );
    static constexpr bool validate(const Size& s) { return s.w >= s.h; }
};

template<> struct fc::mapping<Settings> {
    static constexpr auto fields = fc::schema(
        fc::required<"window">(&Settings::size),
        fc::field<"renderer">(&Settings::api),
        fc::optional_group<"network">(
            fc::required<"ports">(&Settings::ports, [](const auto& v) { return !v.empty(); }),
            fc::field<"timeout_ms">(&Settings::timeout, fc::range(1ms, 10s))
        )
    );
};

namespace {
using fc::errc;
using fc::format;

auto json(std::string_view text) {
    auto doc = fc::parse(text, format::json);
    CHECK(doc);
    return std::move(*doc);
}

void object_tests() {
    auto doc = json(R"({"window":{"w":1920},"renderer":"opengl","network":{"ports":[80,443],"timeout_ms":100}})");
    auto s = doc.get<Settings>();
    CHECK(s && s->api == Backend::opengl && s->size.w == 1920 && s->size.h == 720);
    CHECK(s->ports.size() == 2 && s->ports[1].value == 443 && s->timeout == 100ms);
    CHECK(doc.get<int>("network.ports.1") == 443);
    CHECK(doc.get<Size>("window")->w == 1920);
    CHECK(!doc.get<int>("network.ports.2"));
    CHECK(!doc.get<int>("network.ports.-1"));
    CHECK(!doc.get<int>("window..w"));
    CHECK(!doc.get<int>("renderer.bad"));
    CHECK(!doc.get<int>("network.ports.1."));
    CHECK(!json(R"({"window":{"width":1280,"height":2000}})").get<Settings>());
    CHECK(!json(R"({"window":{"width":1280},"network":{}})").get<Settings>());
    CHECK(!json(R"({"window":{"width":1280},"network":{"ports":[]}})").get<Settings>());
    auto bad = json(R"({"window":{"width":1024},"network":{"ports":[80,65536]}})").get<Settings>();
    CHECK(!bad && bad.error().code == errc::out_of_range && bad.error().path == "/network/ports/1");
    bad = json(R"({"window":{"w":1024},"renderer":"secret-value"})").get<Settings>();
    CHECK(!bad && bad.error().path == "/renderer" && !bad.error().describe().contains("secret-value"));
    bad = json(R"({"window":{"w":1024},"a/~\n":1})").get<Settings>();
    CHECK(!bad && bad.error().path == "/a~1~0\n" && !bad.error().describe().contains('\n'));
    auto arr = json(R"([{"width":1280},{"w":1920}])").get<std::vector<Size>>();
    CHECK(arr && arr->at(1).w == 1920);
    auto toml = fc::parse("[[windows]]\nw=1280\n[[windows]]\nw=1920\nd=1999-12-31", format::toml);
    CHECK(toml && toml->get<int>("windows.1.w") == 1920);
    CHECK(toml->get<fc::temporal>("windows.1.d")->text == "1999-12-31");
}

void transaction_tests() {
    std::string label = "old";
    unsigned width = 1280;
    bool fullscreen = true;
    auto fields = fc::schema(
        fc::required<"name">(label),
        fc::group<"window", "video">(
            fc::required<"width", "w">(width, fc::range(1, 8192)),
            fc::field<"fullscreen">(fullscreen)
        )
    );
    for (auto [input, code] : {
        std::pair{R"({"name":"new"})", errc::missing_key},
        std::pair{R"({"name":"new","window":null})", errc::type_mismatch},
        std::pair{R"({"name":"new","window":{"w":0}})", errc::validation},
        std::pair{R"({"name":"new","window":{"w":-5}})", errc::out_of_range},
        std::pair{R"({"name":"new","window":{"width":800,"w":800}})", errc::duplicate_key},
        std::pair{R"({"name":"new","window":{"w":800,"fullscren":true}})", errc::unknown_key},
        std::pair{R"({"name":"new","window":{"w":800,"fullscreen":"true"}})", errc::type_mismatch}
    }) {
        auto r = json(input).apply(fields);
        CHECK(!r && r.error().code == code);
        CHECK(label == "old" && width == 1280 && fullscreen);
    }
    auto doc = json(R"({"name":"new","video":{"w":800}})");
    CHECK(doc.apply(fields));
    CHECK(label == "new" && width == 800 && fullscreen);
    auto duplicate = fc::schema(fc::field<"x">(width), fc::field<"y">(width));
    auto r = json(R"({"x":1,"y":2})").apply(duplicate);
    CHECK(!r && r.error().code == errc::invalid_schema && width == 800);
    Size same;
    auto overlap = fc::schema(fc::field<"x">(same), fc::field<"y">(same.h));
    CHECK(!json("{}").apply(overlap));
    CHECK(json("{}").apply(fc::schema()));
    CHECK(doc.apply(fc::allow_extra(fc::schema(fc::field<"name">(label)))));
    auto throwing = fc::schema(fc::field<"x">(width), fc::field<"y">(fullscreen,
        [](bool) -> bool { throw std::runtime_error("validation"); }));
    try {
        (void)json(R"({"x":1,"y":false})").apply(throwing);
        CHECK(false);
    } catch (const std::runtime_error&) { CHECK(width == 800 && fullscreen); }
    std::optional<int> count{42};
    auto opt = fc::schema(fc::field<"count">(count));
    CHECK(json("{}").apply(opt) && count == 42);
    CHECK(json(R"({"count":null})").apply(opt) && !count);
}

void conversion_tests() {
    static_assert(fc::range(0, 127)(char{1}));
    static_assert(!fc::range(0u, 127u)(-1));
    CHECK(json("255").get<std::uint8_t>() == 255);
    CHECK(!json("256").get<std::uint8_t>());
    CHECK(!json("-129").get<std::int8_t>());
    CHECK(!json("-1").get<unsigned>());
    CHECK(!json("0").get<bool>());
    CHECK(!json("true").get<int>());
    CHECK(!json("1.0").get<int>());
    CHECK(!json("1e39").get<float>());
    CHECK(!json("1e-80").get<float>());
    CHECK(!json("16777217").get<float>());
    CHECK(json("16777218").get<float>() == 16777218.0f);
    CHECK(json("-9223372036854775808").get<double>());
    CHECK(!json("18446744073709551615").get<double>());
    CHECK(json("18446744073709551615").get<std::uint64_t>());
    CHECK(!json("18446744073709551615").get<std::int64_t>());
    CHECK(!json("0").get<Backend>());
    CHECK(!json("null").get<int>());
    CHECK(json("null").get<std::optional<int>>().value() == std::nullopt);
    CHECK(json(R"("folder/\u00f3")").get<std::filesystem::path>()->generic_u8string() == u8"folder/\u00f3");
    CHECK(json(R"("abc")").get<std::u8string>() == u8"abc");
    auto a = json("[1,2]");
    CHECK(a.get<std::array<int, 2>>() == std::array{1, 2});
    CHECK(a.get<std::array<Port, 2>>()->at(0).value == 1);
    CHECK(!a.get<std::array<int, 3>>());
    CHECK(a.get<std::list<int>>()->size() == 2 && a.get<std::deque<int>>()->front() == 1);
    CHECK(a.get<std::unordered_set<int>>()->size() == 2);
    CHECK(!json("[1,1]").get<std::set<int>>());
    CHECK(a.get<std::pair<int, int>>() == std::pair{1, 2});
    CHECK(json(R"([1,true,"x"])").get<std::tuple<int, bool, std::string>>() == std::tuple{1, true, "x"s});
    CHECK(!json("1").get<std::variant<int, double>>());
    CHECK(std::get<int>(*json("1").get<std::variant<int, std::string>>()) == 1);
    auto obj = json(R"({"a.b":3,"c":4})");
    CHECK(obj.get<std::map<std::string, int>>()->at("a.b") == 3);
    CHECK(obj.get<std::unordered_map<std::string, int>>()->at("c") == 4);
}

void file_tests() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / ("fconf-" + std::to_string(std::random_device{}()));
    CHECK(fs::create_directory(dir));
    for (auto [name, text] : {
        std::pair{"test.TOML", "[window]\nw=1920"},
        std::pair{"test.json", R"({"window":{"w":1920}})"},
        std::pair{"test.jsonc", R"({/*x*/"window":{"w":1920,}})"},
        std::pair{"test.cfg", "[window]\nw = 1920"},
        std::pair{"test.INI", "window.w=1920"},
        std::pair{".env", R"(window={"w":1920})"}
    }) {
        const auto file = dir / name;
        { std::ofstream out(file, std::ios::binary); CHECK(out << text); }
        auto settings = fc::load<Settings>(file);
        CHECK(settings && settings->size.w == 1920);
        unsigned w = 0;
        auto spec = fc::schema(fc::group<"window">(fc::required<"w">(w)));
        CHECK(fc::load_into(file, spec) && w == 1920);
        CHECK(!fc::load_file(file, format::automatic, {.max_file_bytes = 3}));
        CHECK(fs::remove(file));
    }
    const auto file = dir / "text.data";
    { std::ofstream out(file, std::ios::binary); CHECK(out << std::string(16382, ' ') << "{}"); }
    CHECK(!fc::load_file(file));
    CHECK(fc::load_file(file, format::json, {.max_file_bytes = 16384}));
    CHECK(!fc::load_file(file, format::json, {.max_file_bytes = 16383}));
    CHECK(fs::remove(file));
    CHECK(!fc::load_file(file, format::json));
    CHECK(fs::remove(dir));
}
} // namespace

int main() {
    object_tests();
    transaction_tests();
    conversion_tests();
    file_tests();
}
