#pragma once

#include <string>
#include <string_view>

namespace core {

inline constexpr std::string_view archive_entry_prefix = "__crucible_archive_entry_v1_";

inline std::string archive_entry_symbol(std::string_view library) {
    return std::string(archive_entry_prefix) + std::string(library);
}

inline std::string archive_test_symbol(std::string_view library) {
    return "__crucible_archive_tests_v1_" + std::string(library);
}

} // namespace core
