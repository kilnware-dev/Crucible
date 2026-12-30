#pragma once

#include "driver/daemon/coordinator.hpp"
#include <functional>

namespace driver::daemon {

int print(const Message& reply, bool detailed = false);
int execute(const std::filesystem::path& path
#ifdef _WIN32
    , std::wstring_view arguments = {}
#endif
);
int execute_tests(const std::filesystem::path& path, const std::function<void()>& started = {});
// Only issued for a fully proof-closed test image. A reserved generated
// completion status is accepted by the owning resident verdict cache.
int execute_test_selection(const std::filesystem::path& path, std::string_view mask,
    const std::filesystem::path& receipt, const std::function<void()>& started = {});
std::optional<std::string> test_selection_context();
int execute_library_tests(const std::filesystem::path& path, const std::filesystem::path& working_directory,
    const std::function<void()>& started = {});
#ifdef _WIN32
void* launch_console(const std::filesystem::path& path);
#endif
int shell(const std::filesystem::path& file, ArtifactEmitter emitter,
    const std::filesystem::path& installed_provider, std::string_view batch_operation = {},
    std::string_view batch_target = {}, bool enable_mcp = false, bool automatic_builds = true, bool* interactive_started = nullptr, bool plain = false, bool enable_lsp = true, bool incremental_native = false);

} // namespace driver::daemon
