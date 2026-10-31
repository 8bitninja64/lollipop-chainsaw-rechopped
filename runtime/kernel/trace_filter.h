#pragma once
#include <string_view>

namespace lc {
// Match whole categories: cpstats must not enable the per-packet cp trace.
constexpr bool traceFilterMatches(std::string_view filter, std::string_view category) {
    if (category.empty()) return false;
    while (!filter.empty()) {
        const auto begin = filter.find_first_not_of(",; \t\r\n");
        if (begin == std::string_view::npos) break;
        filter.remove_prefix(begin);
        const auto end = filter.find_first_of(",; \t\r\n");
        const auto token = filter.substr(0, end);
        if (token == category || token == "all") return true;
        if (end == std::string_view::npos) break;
        filter.remove_prefix(end + 1);
    }
    return false;
}
}
