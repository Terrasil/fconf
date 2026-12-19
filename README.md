# fconf

Dependency-free C++26 configuration library for TOML, JSON, JSONC, INI, CFG and .env files, with compile-time schemas, type-safe variable binding, nested groups and transactional updates.

## Bind existing variables

Save this as `settings.toml`.

```toml
[video]
width = 1920
height = 1080
fullscreen = true
```

```cpp
#include <fconf/fconf.hpp>
#include <iostream>

namespace fc = fconf;

int main() {
    unsigned width = 1280, height = 720;
    bool fullscreen = false;

    const auto settings = fc::schema(
        fc::group<"video">(
            fc::required<"width", "w">(width, fc::range(320u, 16384u)),
            fc::required<"height", "h">(height, fc::range(240u, 16384u)),
            fc::field<"fullscreen">(fullscreen)
        )
    );

    if (auto ok = fc::load_into("settings.toml", settings); !ok) {
        std::cerr << ok.error().describe() << '\n';
        return 1;
    }
    std::cout << width << 'x' << height << " fullscreen=" << fullscreen << '\n';
}
```

Each key is a compile-time string. The first name is canonical. Subsequent names are aliases. A file supplying both `width` and `w` fails even if the values match. The compiler rejects duplicate schema names in the same scope.

| Declaration | Behavior |
| --- | --- |
| `required<"key">(target, check)` | Missing key fails. The check is optional. |
| `field<"key">(target)` | Absence preserves the existing variable or the member initializer. |
| `group<"key">(...)` | Requires an object and checks its children. |
| `optional_group<"key">(...)` | Skips an absent group. A present group must satisfy its schema. |
| `allow_extra(schema(...))` | Ignores unknown keys in that scope only. The default is strict. |

Use `range(low, high)` for inclusive bounds or a predicate taking `const T&`. A predicate runs only for a supplied value. Explicit `null` clears an optional. A missing required optional still fails.

## Load a complete object

Define mappings once in a header visible before first use. C++ infers each destination type from its member pointer. A nested mapped member creates a group. Use `group` to map a nested object onto members of a flat struct.

```cpp
#include <fconf/fconf.hpp>
#include <iostream>

namespace fc = fconf;

struct Video {
    unsigned width = 1280;
    unsigned height = 720;
    bool fullscreen = false;
};

struct Settings {
    Video video;
    std::vector<std::string> plugins;
};

template<> struct fconf::mapping<Video> {
    static constexpr auto fields = fc::schema(
        fc::required<"width", "w">(&Video::width, fc::range(320u, 16384u)),
        fc::required<"height", "h">(&Video::height, fc::range(240u, 16384u)),
        fc::field<"fullscreen">(&Video::fullscreen)
    );

    static bool validate(const Video& v) {
        return std::uint64_t{v.width} * v.height <= 33'177'600;
    }
};

template<> struct fconf::mapping<Settings> {
    static constexpr auto fields = fc::schema(
        fc::required<"video">(&Settings::video),
        fc::field<"plugins">(&Settings::plugins)
    );
};

int main() {
    auto config = fc::load<Settings>("settings.toml");
    if (!config) {
        std::cerr << config.error().describe() << '\n';
        return 1;
    }
    std::cout << config->video.width << 'x' << config->video.height << '\n';
}
```

The optional `static bool validate(const T&)` runs after the complete object is populated, including initializers. Mapped objects use `T{}` and assignable data members. A supplied object replaces its destination as a unit. Bind individual variables with `group` to preserve omitted fields across reloads.

## Custom types and enums

A converter can construct a type without a default constructor. Return an owning object or an error. Reuse `as<T>` for checked conversion. A converter takes precedence over a mapping and the built-in decoders.

```cpp
#include <fconf/fconf.hpp>

struct Port {
    explicit Port(std::uint16_t p) : value(p) {}
    std::uint16_t value;
};

template<> struct fconf::converter<Port> {
    static fconf::result<Port> decode(const fconf::node& n) {
        auto p = fconf::as<std::uint16_t>(n);
        if (!p) return std::unexpected(std::move(p.error()));
        if (*p == 0) {
            return std::unexpected(fconf::error{
                fconf::errc::invalid_value, n.pos, "Port must be positive"
            });
        }
        return Port{*p};
    }
};

enum class Backend { vulkan, opengl };

template<> struct fconf::enum_traits<Backend> {
    static constexpr std::array values{
        std::pair{"vulkan", Backend::vulkan},
        std::pair{"opengl", Backend::opengl}
    };
};

int main() {
    auto doc = fconf::parse(R"({"ports":[80,443],"api":"vulkan"})", fconf::format::json);
    if (!doc) return 1;
    auto ports = doc->get<std::vector<Port>>("ports");
    auto api = doc->get<Backend>("api");
    return ports && ports->size() == 2 && (*ports)[1].value == 443 && api == Backend::vulkan ? 0 : 1;
}
```

## Documents and types

`load_file(path)` returns a document. `parse(text, format)` parses UTF-8 in memory. Use `std::string_view{data, byte_count}` for raw buffers. Parsing owns the decoded data. The input may be released immediately.

- `doc->get<T>()` decodes the root, including a JSON array or scalar.
- `doc->get<int>("windows.0.width")` follows a dotted path with zero-based array indices. A lookup checks only the requested value. Use a schema for whole-object checks.
- `doc->apply(bindings)` applies a variable schema. `load_into(path, bindings)` combines file loading and application.
- `doc->root()` and `node::get_if<T>()` provide borrowed access while the document lives. Schema names are literal keys. For keys containing dots, use a literal schema name or a string-keyed map.

| Destination | Conversion |
| --- | --- |
| `bool`, integral types | Strict booleans and exact integer ranges. Strings and floating-point values never become integers. |
| `float`, `double`, `long double` | Decimal tokens first become `double`. Narrowing allows normal rounding, rejects overflow and underflow to zero. Integer inputs must be exactly representable. |
| `std::string`, `std::u8string`, `std::filesystem::path` | Owning text from UTF-8. A path is data. The application controls which files it opens. |
| `std::chrono::duration` | Numeric tick count in the destination unit. Name keys accordingly, e.g. `timeout_ms`. |
| `std::optional`, `std::variant`, `std::monostate` | Null, alternative and empty-state support. Exactly one variant alternative must match. |
| `std::vector`, `std::list`, `std::deque`, `std::array`, `std::pair`, `std::tuple` | Recursive array conversion. Fixed sizes must match exactly. |
| `std::set`, `std::unordered_set` | Arrays with unique converted values. |
| `std::map`, `std::unordered_map` | Objects with `std::string` keys. |
| `fconf::temporal` | TOML date, time, local date-time or offset date-time with a kind and normalized text. |
| `fconf::node` | Owning copy of a value or subtree. |

## File formats

The file extension is matched case-insensitively. Override it with an explicit format, e.g. `load_file("app.conf", format::cfg)`. Unknown extensions fail. Keys and enum labels are case-sensitive.

| Extension | Rules |
| --- | --- |
| `.toml` | TOML 1.0 with tables, arrays of tables, dotted keys and temporal types. Integers are signed 64-bit. Non-finite floats and NUL are rejected. |
| `.json` | Strict JSON syntax. Integer range from −2⁶³ through 2⁶⁴ − 1. Decoded duplicate keys fail. |
| `.jsonc` | JSON with line comments, block comments and trailing commas. |
| `.ini`, `.cfg` | One `key=value` assignment per line. Sections such as `[video.window]` and dotted keys create nested objects. |
| `.env` | Flat assignments with optional `export`. Names match `[A-Za-z_][A-Za-z0-9_]*`. No shell evaluation, variable expansion or changes to the process environment. |

The built-in TOML reader parses directly into the document tree. It supports quoted and dotted keys, multiline strings, mixed arrays, inline tables, arrays of tables, decimal and base-prefixed integers, floats, dates and times. It accepts LF and CRLF, normalizes multiline newlines to LF and truncates fractional seconds to nanoseconds. It targets TOML 1.0. Multiline inline tables and trailing commas in inline tables are outside this dialect. Newlines inside a value such as an array are allowed.

INI, CFG and .env accept LF or CRLF and use the same value rules. Lowercase `true`, `false`, `null`, JSON numbers, double-quoted strings, arrays and objects are typed. Single quotes force literal text. Other bare tokens such as `00123` and `10ms` stay strings. An empty right-hand side is an empty string. Comments start with `#` or `;` at the beginning of a line or after whitespace outside quotes. Quote a color such as `color = "#ffffff"`. In INI and CFG, key segments allow ASCII letters, digits, underscores, hyphens and non-ASCII UTF-8 characters. Repeated explicit sections and attempts to extend inline objects fail.

## Validation and limits

All parsing and mapping calls return `std::expected<T, fconf::error>`. Errors expose `code`, `pos.line`, `pos.column`, `message`, `path` and `describe()`. Positions are one-based with byte columns. Mapping errors carry a JSON Pointer such as `/network/ports/1`. Missing keys refer to the parent object. Built-in diagnostics omit input values. Paths may contain key names.

| Limit | Default |
| --- | ---: |
| `max_file_bytes` | 4 MiB including BOM |
| `max_nodes` | 100,000 including root |
| `max_depth` | 32 with root at 0 and a hard ceiling of 64 |
| `max_container_size` | 32,768 entries per object or array |
| `max_key_bytes` | 512 per decoded key |
| `max_string_bytes` | 1 MiB per decoded string |

Pass a `limits` object after the format, e.g. `load_file(path, format::automatic, {.max_file_bytes = 65536, .max_depth = 8})`. Invalid UTF-8, raw or escaped NUL and duplicate keys fail. One UTF-8 BOM is allowed. Limits constrain input and tree size. Temporary parser storage, allocations for target objects and user converters can consume additional memory.

Direct bindings stage conversions and checks before any assignment. They require non-throwing move assignment. Repeated or overlapping object storage is rejected. Keep every binding alive and independent. Never bind a container and an element it owns in the same transaction. Use side-effect-free predicates and converters. Exceptions from custom code and allocation failures propagate. Synchronize concurrent readers when publishing changes. Multiple assignments are observable individually by other threads.

## Build

All parsers are implemented in C++ using only the standard library. CMake builds a static library without external packages. The standalone build prefers C++26 when available. C++23 with `std::expected` and floating-point `std::from_chars` is the minimum. Enable exceptions and use standard floating-point semantics. The build downloads nothing.

```cmake
add_subdirectory(fconf)
target_link_libraries(app PRIVATE fconf::fconf)
```

Build and run the test suites from the repository root.

```sh
cmake -S . -B build -DCMAKE_CXX_STANDARD=26 -DCMAKE_BUILD_TYPE=Release -DFCONF_BUILD_TESTS=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

An installed build supports `find_package(fconf CONFIG REQUIRED)` and the same target. Use `cmake --install build --config Release --prefix <prefix>`.
