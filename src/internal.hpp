#pragma once

#include <fconf/core.hpp>

namespace fconf::detail {

[[noreturn]] inline void fail(errc code, position at, std::string message) {
    throw error{code, at, std::move(message)};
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

} // namespace fconf::detail
