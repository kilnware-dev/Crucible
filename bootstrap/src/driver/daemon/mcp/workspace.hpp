#pragma once
#include "driver/daemon/coordinator.hpp"
#include "driver/daemon/editor_inspection.hpp"
#include "driver/daemon/local_transport.hpp"
#include "driver/daemon/manifest.hpp"
#include <atomic>
#include <mutex>

namespace driver::daemon {
// Caller holds the workspace owner mutex; this query never performs wire I/O.
Message inspect_mcp_workspace(const Message& query, const std::atomic_uint& pending_editor_inputs,
    const std::string& identity, const Manifest& manifest, const std::string& selected,
    const std::string& profile, const std::string& platform,
    const std::map<std::string, std::string>& active, Coordinator& coordinator);
void serve_mcp_workspace(Listener& listener, std::stop_token stop, std::mutex& mutex,
    const std::atomic_uint& pending_editor_inputs, const std::string& identity,
    const Manifest& manifest, const std::string& selected, const std::string& profile,
    const std::string& platform, const std::map<std::string, std::string>& active, Coordinator& coordinator,
    const EditorInspectionStore& inspection);
}
