#pragma once

#include <algorithm>
#include <ostream>
#include <string>
#include <string_view>

namespace driver::daemon {

inline void write_progress(std::ostream& out, std::string_view operation,
    std::size_t complete, std::size_t total, std::string_view stage, std::string_view target) {
    constexpr std::size_t width = 16;
    out << '[' << operation << "] ";
    if (total) {
        complete = std::min(complete, total);
        const auto filled = complete * width / total;
        out << '[' << std::string(filled, '=') << std::string(width - filled, '.') << "] "
            << complete << '/' << total << " | ";
    }
    out << stage << ' ' << target << '\n' << std::flush;
}

} // namespace driver::daemon
