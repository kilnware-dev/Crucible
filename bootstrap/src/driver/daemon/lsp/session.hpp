#pragma once

#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/editor_inspection.hpp"
#include "driver/daemon/local_transport.hpp"
#include <mutex>
#include <atomic>
#include <stop_token>
#include "driver/daemon/manifest.hpp"
#include <functional>
#include <syncstream>
namespace driver::daemon {

int run_language_server(const std::filesystem::path& file, Manifest& manifest,
    std::string& selected, std::string& profile, std::string& platform, const core::DiagnosticOptions& options,
    Connection& connection, std::stop_token stop, std::mutex& workspace_mutex,
    std::atomic_uint& pending_editor_inputs, EditorInspectionStore* inspection,
    std::optional<std::string>& manifest_snapshot,
    std::map<std::string, std::map<std::filesystem::path, std::uint64_t>>& versions,
    std::function<void(const std::string&)>& target_opened, std::function<void()>& configuration_changed,
    std::function<void()>& build_progress,
    Coordinator& coordinator, std::map<std::string, std::string>& active,
    const std::function<Message(std::vector<std::string>)>& request,
    const std::function<void(const std::string&)>& open,
    const std::function<std::filesystem::path(const std::string&, const Message&)>& publish,
    const std::function<std::filesystem::path(const std::string&)>& artifact_destination,
    const std::function<bool(const std::string&, const Message&)>& publication_current,
    const std::function<bool(const std::string&)>& library_target,
    const std::function<void()>& refresh_order, const std::function<std::vector<std::string>(const std::string&, bool)>& dependency_order,
    bool strict_build_dependencies);

} // namespace driver::daemon
