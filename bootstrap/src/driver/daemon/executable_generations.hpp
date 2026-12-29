#pragma once

#include <cstdint>
#include "driver/daemon/coordinator.hpp"
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace driver::daemon {

// Reserved generated filenames. A debug executable is linked under this
// name, so LLD writes the same unique basename into its CodeView PDB record.
// The public generation stays beside the canonical output: the application's
// DLL and adjacent-file search directory does not change.
inline constexpr std::string_view executable_generation_prefix = ".crucible-exe-";
inline std::filesystem::path executable_generation_name(std::uint64_t id, std::string_view extension) {
    return std::filesystem::path(std::string(executable_generation_prefix) + std::to_string(id) + std::string(extension));
}
inline bool executable_generation_file(const std::filesystem::path& path) {
    const auto name = path.filename().string();
    return name.starts_with(executable_generation_prefix);
}

struct LaunchObservation {
    Coordinator::LaunchState state;
    std::map<std::string, std::string> prerequisites;
    bool waiting_prerequisites{};
    std::string failure;
};

struct LaunchImage {
    std::filesystem::path executable;
    std::string lease;
};

} // namespace driver::daemon
