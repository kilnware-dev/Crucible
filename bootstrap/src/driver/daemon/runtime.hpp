#pragma once

#include "driver/daemon/coordinator.hpp"

namespace driver::daemon {

int print(const Message& reply, bool detailed = false);
int execute(const std::filesystem::path& path
#ifdef _WIN32
    , std::wstring_view arguments = {}
#endif
);
int execute_tests(const std::filesystem::path& path);
int execute_library_tests(const std::filesystem::path& path, const std::filesystem::path& working_directory);
#ifdef _WIN32
void launch_console(const std::filesystem::path& path);
#endif
int shell(const std::filesystem::path& file, ArtifactEmitter emitter,
    const std::filesystem::path& installed_provider, std::string_view batch_operation = {},
    std::string_view batch_target = {}, bool enable_mcp = false);

} // namespace driver::daemon
