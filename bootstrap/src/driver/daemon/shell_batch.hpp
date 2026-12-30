#pragma once

#include "driver/daemon/shell_graph.hpp"
#include "driver/daemon/shell_progress.hpp"
#include <chrono>
#include <functional>

namespace driver::daemon {

struct ShellPreparedTarget {
    int status{};
    std::filesystem::path artifact;
    std::string revision;
    std::chrono::milliseconds elapsed{};
};

ShellPreparedTarget prepare_shell_target(const Manifest& manifest,
    const std::optional<std::string>& manifest_snapshot, const std::string& selected,
    std::string_view operation, ShellDependencyGraph& graph,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<void(const std::string&)>& invalidate_foreign,
    const std::function<bool(const std::string&, const Message&)>& publication_current = {},
    const ProgressReporter& report_progress = {});

int run_shell_batch(const Manifest& manifest, const std::optional<std::string>& manifest_snapshot,
    const std::string& selected, std::string_view operation, const std::string& profile,
    const std::string& platform, ShellDependencyGraph& graph,
    const std::function<void()>& start_profile,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<void(const std::string&)>& invalidate_foreign);

} // namespace driver::daemon
